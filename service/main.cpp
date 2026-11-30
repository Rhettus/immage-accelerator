/*
 * Immage Accelerator - service daemon
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Loads JSON configuration, starts modules, opens the HTTP API, and announces
 * itself on the LAN through morfBeacon. Service-specific behavior belongs in
 * modules (see IModule).
 */

#include <QCoreApplication>
#include <QCommandLineParser>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QTextStream>

#include <morfphoto/Service.h>
#include <morfphoto/ModuleFactory.h>
#include <morfphoto/Paths.h>
#include <morfphoto/Version.h>

using morfphoto::ServiceConfig;

namespace {

// Short service identifier used in /etc, /var/lib, and the systemd unit.
const QString kServiceName = QStringLiteral("morfphoto");

QTextStream& out() { static QTextStream s(stdout); return s; }
QTextStream& err() { static QTextStream s(stderr); return s; }

// Merge recursively: keys in `overlay` replace keys in `base`. Objects are merged
// deeply; any other value (array or scalar) replaces the base value. This layers
// editable state overrides over the administrator configuration in /etc.
void mergeInto(QJsonObject& base, const QJsonObject& overlay) {
    for (auto it = overlay.constBegin(); it != overlay.constEnd(); ++it) {
        const QJsonValue bv = base.value(it.key());
        if (bv.isObject() && it.value().isObject()) {
            QJsonObject merged = bv.toObject();
            mergeInto(merged, it.value().toObject());
            base[it.key()] = merged;
        } else {
            base[it.key()] = it.value();
        }
    }
}

QString findDefaultConfig() {
    const QString exeDir = QCoreApplication::applicationDirPath();
    const QStringList candidates = {
        QDir::current().filePath("morfphoto.json"),
        QDir(exeDir).filePath("morfphoto.json"),
        QDir(exeDir).filePath("config/morfphoto.json"),
#ifdef Q_OS_UNIX
        QStringLiteral("/etc/morfsystem/morfphoto/morfphoto.json"),
        QStringLiteral("/etc/morfphoto/morfphoto.json"),   // legacy location before configuration moved under /etc/morfsystem
#endif
    };
    for (const QString& c : candidates)
        if (QFileInfo::exists(c))
            return c;
    return {};
}

// Fallback configuration: the `photo` module with no parameters (no roots, database
// under the state directory), so the service can start and answer /status without a config.
ServiceConfig fallbackConfig() {
    ServiceConfig c;
    morfphoto::ModuleDef ex;
    ex.type = QStringLiteral("photo");
    ex.id   = QStringLiteral("photo-1");
    c.modules.push_back(ex);
    return c;
}

// Read a JSON file as an object. `required` distinguishes an allowed missing file
// (optional overrides) from a hard error (the requested admin configuration).
bool readJsonObject(const QString& path, bool required, QJsonObject* out, QString* error) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (!required) { *out = QJsonObject(); return true; }
        *error = QStringLiteral("cannot open %1: %2").arg(path, f.errorString());
        return false;
    }
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        *error = QStringLiteral("invalid JSON in %1: %2").arg(path, pe.errorString());
        return false;
    }
    *out = doc.object();
    return true;
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("Immage Accelerator"));
    QCoreApplication::setApplicationVersion(morfphoto::version());

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Immage Accelerator - persistent local photo-library indexing "
                       "(HTTP API + morfBeacon LAN announcement)."));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption configOpt({"c", "config"},
        QStringLiteral("JSON configuration file."), QStringLiteral("path"));
    QCommandLineOption listOpt("list-types",
        QStringLiteral("List available module types and exit."));
    QCommandLineOption loopbackOpt("loopback-http-port",
        QStringLiteral("Listen only on 127.0.0.1 at the specified port."),
        QStringLiteral("port"));
    parser.addOption(loopbackOpt);
    parser.addOption(configOpt);
    parser.addOption(listOpt);
    parser.process(app);

    if (parser.isSet(listOpt)) {
        out() << "Available module types: "
              << morfphoto::ModuleFactory::knownTypes().join(", ") << '\n';
        return 0;
    }

    ServiceConfig config;
    QString configPath = parser.value(configOpt);
    if (configPath.isEmpty())
        configPath = findDefaultConfig();

    if (configPath.isEmpty()) {
        err() << "Aucune configuration trouvee : demarrage avec un module 'photo' sans racine. "
                 "Fournir --config pour indexer une phototheque.\n";
        config = fallbackConfig();
    } else {
        QString error;
        QJsonObject base;
        if (!readJsonObject(configPath, /*required=*/true, &base, &error)) {
            err() << "Erreur de configuration : " << error << '\n';
            return 2;
        }
        out() << "Configuration chargee : " << configPath << '\n';

        // SUPERPOSITION (doctrine FILESYSTEM.md) : la config admin de /etc reste la
        // reference en lecture seule ; les preferences modifiees a l'execution
        // (UI web) vivent dans l'etat et sont appliquees PAR-DESSUS. Absence de
        // surcharges = cas normal, pas une erreur.
        const QString overridePath = morfphoto::Paths::overrideConfigFile(kServiceName);
        QJsonObject overrides;
        if (!readJsonObject(overridePath, /*required=*/false, &overrides, &error)) {
            err() << "Surcharges ignorees (" << overridePath << ") : " << error << '\n';
        } else if (!overrides.isEmpty()) {
            mergeInto(base, overrides);
            out() << "Surcharges appliquees : " << overridePath << '\n';
        }
        config = ServiceConfig::fromJson(base);
    }

    // Appliquer apres les surcharges persistantes pour conserver l'isolation du proxy.
    if (parser.isSet(loopbackOpt)) {
        bool valid = false;
        const quint16 port = parser.value(loopbackOpt).toUShort(&valid);
        if (!valid || port == 0) {
            err() << "Port invalide pour --loopback-http-port (1-65535).\n";
            return 2;
        }
        config.httpPort = port;
        config.bindAddress = QStringLiteral("127.0.0.1");
    }

    morfphoto::Service service(config);
    for (const QString& w : service.warnings())
        err() << "Avertissement : " << w << '\n';

    if (!service.start()) {
        err() << "Le serveur HTTP n'a pas pu ecouter sur le port "
              << config.httpPort << " (deja utilise ?).\n";
        return 3;
    }

    out() << "Immage Accelerator v" << morfphoto::version() << " started: "
          << service.moduleCount() << " module(s), API http://"
          << config.bindAddress << ':' << service.httpPort()
          << "/  (GET /status /healthz ; GET /api/v1/photos ; POST /api/v1/index)\n";
    out().flush();

    return app.exec();
}
