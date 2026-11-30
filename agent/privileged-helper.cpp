/*
 * morfPhoto - deliberately narrow Linux privilege boundary
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Le service morfPhoto tourne sans privilege. Monter un partage SMB en cifs
 * exige root. Ce binaire setuid EST la seule porte privilegiee : une source
 * (hostname slug) = un montage sous /mnt/photos_<slug> (lecture seule par
 * defaut, ou lecture/ecriture si la source est declaree qualifiable), un
 * fichier /etc/morfsystem/smb-photos-<slug>.cred, une ligne fstab, et
 * l'ajout idempotent de cette racine dans morfphoto.json. Rien d'autre.
 *
 * Invariants DURS :
 *   - execution root obligatoire, Linux uniquement ;
 *   - point de montage cree : uniquement /mnt/photos_<slug> ;
 *   - montage cifs ro par defaut ; rw seulement si demande (source qualifiable),
 *     et morfPhoto n'y ecrit alors QUE le sidecar `.morfphoto.json`, jamais les
 *     photos ; options figees (sans nofail au test) ;
 *   - mot de passe sur stdin, jamais en argv ;
 *   - un fichier d'identifiants par slug (jamais d'ecrasement croise) ;
 *   - fstab et morfphoto.json d'une source ne touchent jamais une autre ;
 *   - la racine n'est ajoutee au JSON qu'apres validation reelle du montage.
 *
 * Verbes :
 *   probe
 *   mount   <host> <share> <slug> [rw|ro]   (identifiants : 2 lignes sur stdin ;
 *                                            mode optionnel, defaut ro)
 *   unmount <mountpoint>
 *   restart-service
 */

#include "morfphoto/SmbSourceNaming.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QTextStream>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

constexpr auto kConfigJson = "/etc/morfsystem/morfphoto/morfphoto.json";
constexpr auto kFstab      = "/etc/fstab";

// UID/GID du *appelant* (compte du service), captures avant setuid(0).
// Les fichiers CIFS doivent rester lisibles par ce compte, pas par root.
quint32 g_fileUid = 0;
quint32 g_fileGid = 0;

struct CmdResult {
    bool    ok = false;
    int     code = -1;
    QString output;
};

struct Report {
    bool       ok = false;
    bool       restartNeeded = false;
    bool       alreadyConfigured = false;
    QString    code;
    QString    message;
    QString    slug;
    QString    mountpoint;
    QString    credentials;
    QJsonArray steps;
};

void addStep(Report& r, const QString& id, bool ok, const QString& detail = {}) {
    QJsonObject s;
    s[QStringLiteral("id")] = id;
    s[QStringLiteral("ok")]  = ok;
    if (!detail.isEmpty())
        s[QStringLiteral("detail")] = detail;
    r.steps.append(s);
}

QJsonObject reportJson(const Report& r) {
    QJsonObject o;
    o[QStringLiteral("ok")]                 = r.ok;
    o[QStringLiteral("restart_needed")]     = r.restartNeeded;
    o[QStringLiteral("already_configured")] = r.alreadyConfigured;
    o[QStringLiteral("code")]               = r.code;
    o[QStringLiteral("detail")]             = r.message;
    o[QStringLiteral("slug")]               = r.slug;
    o[QStringLiteral("mountpoint")]         = r.mountpoint;
    o[QStringLiteral("credentials")]        = r.credentials;
    o[QStringLiteral("steps")]              = r.steps;
    return o;
}

int emitReport(const Report& r, int exitCode) {
    QTextStream(stdout) << QJsonDocument(reportJson(r)).toJson(QJsonDocument::Compact) << '\n';
    if (!r.ok && !r.message.isEmpty())
        QTextStream(stderr) << r.message << '\n';
    return exitCode;
}

int fail(Report& r, const QString& code, const QString& message) {
    r.ok = false;
    r.code = code;
    r.message = message;
    return emitReport(r, 2);
}

int refuse(const QString& message) {
    Report r;
    r.code = QStringLiteral("invalid_request");
    r.message = message;
    return fail(r, r.code, message);
}

// Chemin ABSOLU d'un outil systeme. Ce binaire tourne en root et est lance par un
// compte non privilegie : resoudre « mount » via le PATH de l'appelant laisserait ce
// dernier substituer son propre binaire. Seuls des dossiers appartenant a root sont
// consultes (usrmerge : /bin pointe vers /usr/bin, sinon l'ancien emplacement).
QString absoluteTool(const QString& name) {
    if (name.contains(QLatin1Char('/')))
        return name;
    for (const char* dir : {"/usr/bin", "/bin", "/usr/sbin", "/sbin"}) {
        const QString candidate = QLatin1String(dir) + QLatin1Char('/') + name;
        if (QFileInfo::exists(candidate))
            return candidate;
    }
    return QStringLiteral("/usr/bin/") + name;
}

// Environnement impose aux sous-processus : jamais celui de l'appelant (PATH, LD_*,
// variables de locale...). LC_ALL=C fige aussi la langue des messages de mount que
// classifyMountError() compare en anglais. mount appelle mount.cifs via ce PATH.
QProcessEnvironment cleanEnvironment() {
    QProcessEnvironment env;
    env.insert(QStringLiteral("PATH"), QStringLiteral("/usr/sbin:/usr/bin:/sbin:/bin"));
    env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
    return env;
}

CmdResult run(const QString& program, const QStringList& arguments, int timeoutMs = 45000) {
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.setProcessEnvironment(cleanEnvironment());
    process.start(absoluteTool(program), arguments);
    CmdResult out;
    if (!process.waitForStarted(10000)) {
        out.output = QStringLiteral("could not start %1").arg(program);
        return out;
    }
    if (!process.waitForFinished(timeoutMs)) {
        process.kill();
        process.waitForFinished(3000);
        out.output = QStringLiteral("%1 did not respond before the timeout").arg(program);
        return out;
    }
    out.code   = process.exitCode();
    out.output = QString::fromUtf8(process.readAll()).trimmed();
    out.ok     = process.exitStatus() == QProcess::NormalExit && out.code == 0;
    return out;
}

QString classifyMountError(const QString& output) {
    const QString u = output.toUpper();
    // Le statut NT/SMB prime sur errno (-13 = EACCES). mount.cifs peut coller
    // « return code = -13 » après STATUS_ACCOUNT_LOCKED_OUT : ce n'est pas un ACL.
    if (u.contains(QLatin1String("STATUS_ACCOUNT_LOCKED_OUT"))
        || u.contains(QLatin1String("NT_STATUS_ACCOUNT_LOCKED_OUT")))
        return QStringLiteral("account_locked");
    if (u.contains(QLatin1String("STATUS_ACCOUNT_DISABLED"))
        || u.contains(QLatin1String("NT_STATUS_ACCOUNT_DISABLED"))
        || u.contains(QLatin1String("STATUS_ACCOUNT_EXPIRED"))
        || u.contains(QLatin1String("NT_STATUS_ACCOUNT_EXPIRED"))
        || u.contains(QLatin1String("STATUS_PASSWORD_EXPIRED"))
        || u.contains(QLatin1String("NT_STATUS_PASSWORD_EXPIRED"))
        || u.contains(QLatin1String("STATUS_PASSWORD_MUST_CHANGE"))
        || u.contains(QLatin1String("NT_STATUS_PASSWORD_MUST_CHANGE")))
        return QStringLiteral("account_locked");
    if (u.contains(QLatin1String("STATUS_LOGON_FAILURE"))
        || u.contains(QLatin1String("NT_STATUS_LOGON_FAILURE"))
        || u.contains(QLatin1String("NT_STATUS_WRONG_PASSWORD"))
        || u.contains(QLatin1String("NT_STATUS_LOGON_TYPE_NOT_GRANTED")))
        return QStringLiteral("auth_failed");
    if (u.contains(QLatin1String("NT_STATUS_BAD_NETWORK_NAME"))
        || u.contains(QLatin1String("NT_STATUS_OBJECT_NAME_NOT_FOUND"))
        || u.contains(QLatin1String("NT_STATUS_BAD_NETWORK_PATH")))
        return QStringLiteral("share_not_found");
    // mount.cifs (non root reel) : "permission denied: no match ... /etc/fstab".
    // Ce n'est PAS un refus ACL sur le partage Windows.
    if ((u.contains(QLatin1String("NO MATCH")) && u.contains(QLatin1String("FSTAB")))
        || u.contains(QLatin1String("FOUND IN /ETC/FSTAB")))
        return QStringLiteral("cifs_needs_root");
    if (u.contains(QLatin1String("NT_STATUS_ACCESS_DENIED"))
        || u.contains(QLatin1String("STATUS_ACCESS_DENIED")))
        return QStringLiteral("permission_denied");
    if (u.contains(QLatin1String("NT_STATUS_HOST_UNREACHABLE"))
        || u.contains(QLatin1String("ENETUNREACH"))
        || u.contains(QLatin1String("ETIMEDOUT"))
        || u.contains(QLatin1String("NO ROUTE"))
        || u.contains(QLatin1String("CONNECTION TIMED OUT"))
        || u.contains(QLatin1String("CONNECTION REFUSED"))
        || u.contains(QLatin1String("UNKNOWN HOST"))
        || u.contains(QLatin1String("COULD NOT RESOLVE ADDRESS"))
        || u.contains(QLatin1String("NAME OR SERVICE NOT KNOWN")))
        return QStringLiteral("host_unreachable");
    return QStringLiteral("cifs_mount_failed");
}

QString humanFor(const QString& code, const QString& raw) {
    if (code == QLatin1String("auth_failed"))
        return QStringLiteral(
            "Could not authenticate the account with the SMB share. Check the username and "
            "password used for network access. Use the Windows account username, not an email "
            "address. For a local account, use its Windows sign-in password. For a Microsoft "
            "account, use the associated Microsoft account password. Do not use a Windows Hello "
            "PIN or passkey.")
            + (raw.isEmpty() ? QString() : QStringLiteral(" [%1]").arg(raw));
    if (code == QLatin1String("account_locked"))
        return QStringLiteral(
            "The account used to access the SMB share is locked (STATUS_ACCOUNT_LOCKED_OUT). "
            "Unlock the Windows account and try again.")
            + (raw.isEmpty() ? QString() : QStringLiteral(" [%1]").arg(raw));
    if (code == QLatin1String("share_not_found"))
        return QStringLiteral(
            "The SMB share was not found on the source computer. Check that the Windows share "
            "exists and that the firewall allows SMB.");
    if (code == QLatin1String("host_unreachable"))
        return QStringLiteral(
            "The source computer cannot be reached from the server. Check the address and local "
            "network, and make sure the computer is powered on.");
    if (code == QLatin1String("cifs_needs_root"))
        return QStringLiteral(
            "mount.cifs refused the mount because the process does not have real root identity. "
            "The setuid helper retained the service's real UID, so an fstab entry is required "
            "for the first attempt. Update morfPhoto and try again.");
    if (code == QLatin1String("permission_denied"))
        return QStringLiteral(
            "Authentication succeeded, but the account does not have permission to read the share.");
    if (code == QLatin1String("cifs_utils_missing"))
        return QStringLiteral(
            "cifs-utils is missing from the server (mount.cifs was not found). Install the package "
            "and try again.");
    if (!raw.isEmpty())
        return raw;
    return QStringLiteral("CIFS mount failed");
}

struct MountInfo {
    bool    present = false;
    QString fstype;
    QString source;
    QString options;   // colonne 4 de /proc/mounts (ex. "rw,relatime,...")

    // Un montage cifs liste toujours "ro" ou "rw" en tete de ses options.
    bool writable() const {
        return options.split(QLatin1Char(',')).contains(QStringLiteral("rw"));
    }
};

MountInfo readMount(const QString& mountpoint) {
    MountInfo info;
    QFile f(QStringLiteral("/proc/mounts"));
    if (!f.open(QIODevice::ReadOnly))
        return info;
    const QByteArray needle = QStringLiteral(" %1 ").arg(mountpoint).toUtf8();
    for (const QByteArray& line : f.readAll().split('\n')) {
        if (!line.contains(needle))
            continue;
        const QList<QByteArray> cols = line.simplified().split(' ');
        if (cols.size() < 3)
            continue;
        if (QString::fromUtf8(cols.at(1)) != mountpoint)
            continue;
        info.present = true;
        info.source  = QString::fromUtf8(cols.at(0));
        info.fstype  = QString::fromUtf8(cols.at(2));
        if (cols.size() >= 4)
            info.options = QString::fromUtf8(cols.at(3));
        return info;
    }
    return info;
}

QByteArray credBytes(const QString& user, const QString& password) {
    return QStringLiteral("username=%1\npassword=%2\n").arg(user, password).toUtf8();
}

bool sameCredentials(const QString& path, const QByteArray& wanted) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    return f.readAll() == wanted;
}

#ifdef Q_OS_UNIX
// Ecriture ATOMIQUE d'un fichier : temporaire cree dans le MEME dossier avec le mode
// final des la creation (O_EXCL, jamais de lien suivi), proprietaire pose avant toute
// donnee, fsync, puis rename. Un echec ne laisse jamais un fichier tronque a la place
// de l'original, et un mot de passe n'est jamais lisible avec un mode permissif.
bool writeFileAtomic(const QString& path, const QByteArray& data,
                     mode_t mode, uid_t uid, gid_t gid) {
    const QByteArray target = path.toUtf8();
    const QByteArray tmp = target + ".tmp-morfphoto";
    ::unlink(tmp.constData());
    const int fd = ::open(tmp.constData(),
                          O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    bool ok = ::fchmod(fd, mode) == 0 && ::fchown(fd, uid, gid) == 0;
    qint64 done = 0;
    while (ok && done < data.size()) {
        const ssize_t n = ::write(fd, data.constData() + done, size_t(data.size() - done));
        if (n <= 0)
            ok = false;
        else
            done += n;
    }
    ok = ok && ::fsync(fd) == 0;
    ok = (::close(fd) == 0) && ok;
    ok = ok && ::rename(tmp.constData(), target.constData()) == 0;
    if (!ok) {
        ::unlink(tmp.constData());
        return false;
    }
    // Rendre le rename durable : fsync du dossier parent (echec non bloquant).
    const QByteArray dir = QFileInfo(path).absolutePath().toUtf8();
    const int dfd = ::open(dir.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        (void)::fsync(dfd);
        ::close(dfd);
    }
    return true;
}

// Proprietaire et mode d'un fichier existant, ou les valeurs par defaut fournies.
void existingOwnerAndMode(const QString& path, mode_t* mode, uid_t* uid, gid_t* gid) {
    struct stat st{};
    if (::stat(path.toUtf8().constData(), &st) == 0) {
        *mode = st.st_mode & 07777;
        *uid  = st.st_uid;
        *gid  = st.st_gid;
    }
}
#endif

bool writeCredentials(const QString& path, const QByteArray& body) {
    // 0600 root:root des la creation du fichier temporaire (voir writeFileAtomic).
    return writeFileAtomic(path, body, S_IRUSR | S_IWUSR, 0, 0);
}

QString fstabLine(const QString& host, const QString& share,
                  const QString& mountpoint, const QString& cred, bool writable) {
    // nofail + automount : uniquement pour la persistance, APRES un montage
    // manuel deja valide. uid/gid = utilisateur reel (compte du service).
    // Mode rw uniquement pour une source qualifiable : morfPhoto n'y ecrit QUE le
    // sidecar `.morfphoto.json`, jamais les photos. Les archives restent en ro.
    // soft + echo_interval court : si la machine source s'endort, les E/S echouent
    // vite (~2 x echo_interval) au lieu de bloquer jusqu'au timeout CIFS par defaut
    // (~180 s). Sans ca, un simple stat sur le montage fige tout appelant (c'est ce
    // qui faisait paraitre morfMonitor « defaillant » la nuit). hard bloquerait ~180 s.
    const QString mode = writable ? QStringLiteral("rw") : QStringLiteral("ro");
    return QStringLiteral(
        "//%1/%2 %3 cifs credentials=%4,%5,uid=%6,gid=%7,iocharset=utf8,vers=3.0,"
        "soft,echo_interval=10,nofail,x-systemd.automount 0 0")
        .arg(host, share, mountpoint, cred, mode)
        .arg(g_fileUid).arg(g_fileGid);
}

bool ensureFstab(const QString& host, const QString& share,
                 const QString& mountpoint, const QString& cred, bool writable, bool* changed) {
    const QString line = fstabLine(host, share, mountpoint, cred, writable);
    const QByteArray needle = QStringLiteral(" %1 ").arg(mountpoint).toUtf8();

    QFile f(QString::fromLatin1(kFstab));
    if (!f.open(QIODevice::ReadOnly))
        return false;
    QList<QByteArray> lines = f.readAll().split('\n');
    f.close();
    // Le dernier element vide (apres le \n final) ajouterait une ligne blanche a chaque ecriture.
    if (!lines.isEmpty() && lines.last().isEmpty())
        lines.removeLast();

    QByteArray kept;
    bool found = false;
    bool identical = false;
    for (const QByteArray& raw : lines) {
        if (raw.trimmed().isEmpty() && kept.isEmpty())
            continue;
        if (raw.contains(needle)) {
            found = true;
            if (QString::fromUtf8(raw.trimmed()) == line) {
                identical = true;
                kept += raw;
                kept += '\n';
            } else {
                kept += line.toUtf8();
                kept += '\n';
            }
            continue;
        }
        kept += raw;
        kept += '\n';
    }
    if (!found) {
        if (!kept.isEmpty() && !kept.endsWith('\n'))
            kept += '\n';
        kept += line.toUtf8();
        kept += '\n';
    }
    const bool needWrite = !found || !identical;
    if (changed)
        *changed = needWrite;
    if (!needWrite)
        return true;
    // fstab est critique au demarrage : remplacement atomique, mode et proprietaire
    // d'origine conserves (0644 root:root par defaut).
    mode_t mode = 0644;
    uid_t uid = 0;
    gid_t gid = 0;
    existingOwnerAndMode(QString::fromLatin1(kFstab), &mode, &uid, &gid);
    return writeFileAtomic(QString::fromLatin1(kFstab), kept, mode, uid, gid);
}

bool dirIsReadable(const QString& mountpoint) {
    QDir dir(mountpoint);
    if (!dir.exists())
        return false;
    // entryList force une lecture du repertoire : un dossier local vide non monte
    // "reussit" aussi, d'ou le controle /proc/mounts + type cifs AVANT cet appel.
    (void)dir.entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden);
    return dir.isReadable();
}

bool addRootToConfig(const QString& mountpoint, bool* changed, QString* error) {
    QFile f(QString::fromLatin1(kConfigJson));
    if (!f.exists()) {
        *error = QStringLiteral("%1 was not found").arg(QLatin1String(kConfigJson));
        return false;
    }
    if (!f.open(QIODevice::ReadOnly)) {
        *error = QStringLiteral("could not read %1").arg(QLatin1String(kConfigJson));
        return false;
    }
    const QByteArray original = f.readAll();
    f.close();

    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(original, &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        *error = QStringLiteral("invalid JSON before modification: %1").arg(pe.errorString());
        return false;
    }

    QJsonObject root = doc.object();
    QJsonArray modules = root.value(QStringLiteral("modules")).toArray();
    bool foundRoots = false;
    bool already = false;
    QJsonArray newModules;
    for (const QJsonValue& v : modules) {
        QJsonObject mod = v.toObject();
        if (!mod.contains(QStringLiteral("roots"))) {
            newModules.append(mod);
            continue;
        }
        foundRoots = true;
        QJsonArray roots = mod.value(QStringLiteral("roots")).toArray();
        for (const QJsonValue& r : roots) {
            if (r.toString() == mountpoint)
                already = true;
        }
        if (!already)
            roots.append(mountpoint);
        mod[QStringLiteral("roots")] = roots;
        newModules.append(mod);
    }
    if (!foundRoots) {
        *error = QStringLiteral("no roots section in morfphoto.json");
        return false;
    }
    if (changed)
        *changed = !already;
    if (already)
        return true;

    root[QStringLiteral("modules")] = newModules;
    const QByteArray next = QJsonDocument(root).toJson(QJsonDocument::Indented);

    // Revalider AVANT d'ecraser : une generation cassee ne doit jamais remplacer
    // le fichier en place.
    QJsonParseError pe2{};
    if (QJsonDocument::fromJson(next, &pe2).isNull()
        || pe2.error != QJsonParseError::NoError) {
        *error = QStringLiteral("generated invalid JSON: %1").arg(pe2.errorString());
        return false;
    }

    const QString bak = QString::fromLatin1(kConfigJson) + QStringLiteral(".bak-smb");
    QFile::remove(bak);
    QFile::copy(QString::fromLatin1(kConfigJson), bak);

    // Remplacement atomique, mode 0644 EXPLICITE (le service non privilegie doit relire
    // le fichier, quel que soit l'umask de l'appelant), proprietaire d'origine conserve.
    mode_t ignoredMode = 0644;   // le mode d'origine est volontairement ecrase par 0644
    uid_t uid = 0;
    gid_t gid = 0;
    existingOwnerAndMode(QString::fromLatin1(kConfigJson), &ignoredMode, &uid, &gid);
    if (!writeFileAtomic(QString::fromLatin1(kConfigJson), next, 0644, uid, gid)) {
        *error = QStringLiteral("could not replace morfphoto.json; original preserved");
        return false;
    }
    return true;
}

int doMount(const QString& host, const QString& share, const QString& slug, bool writable) {
    Report r;
    r.slug        = slug;
    r.mountpoint  = morfphoto::mountpointForSlug(slug);
    r.credentials = morfphoto::credentialsPathForSlug(slug);

    addStep(r, QStringLiteral("source_identified"), true, host);
    addStep(r, QStringLiteral("hostname_normalized"), true, slug);

    QTextStream in(stdin);
    const QString user     = in.readLine();
    const QString password = in.readLine();
    if (user.isEmpty()) {
        addStep(r, QStringLiteral("smb_auth"), false, QStringLiteral("missing username"));
        return fail(r, QStringLiteral("auth_failed"),
                    QStringLiteral("missing username on stdin"));
    }

    if (!QFile::exists(QStringLiteral("/sbin/mount.cifs"))
        && !QFile::exists(QStringLiteral("/usr/sbin/mount.cifs"))) {
        addStep(r, QStringLiteral("cifs_mounted"), false,
                QStringLiteral("mount.cifs not found"));
        return fail(r, QStringLiteral("cifs_utils_missing"),
                    humanFor(QStringLiteral("cifs_utils_missing"), {}));
    }

    if (!QDir().mkpath(r.mountpoint) || !QDir(r.mountpoint).exists()) {
        addStep(r, QStringLiteral("mountpoint_created"), false, r.mountpoint);
        return fail(r, QStringLiteral("mountpoint_create_failed"),
                    QStringLiteral("could not create mount point %1")
                        .arg(r.mountpoint));
    }
    addStep(r, QStringLiteral("mountpoint_created"), true, r.mountpoint);

    const QByteArray wanted = credBytes(user, password);
    const bool credsUnchanged = sameCredentials(r.credentials, wanted);
    if (!writeCredentials(r.credentials, wanted)) {
        addStep(r, QStringLiteral("credentials_written"), false, r.credentials);
        return fail(r, QStringLiteral("credentials_failed"),
                    QStringLiteral("could not write credentials file %1")
                        .arg(r.credentials));
    }
    addStep(r, QStringLiteral("credentials_written"), true, r.credentials);
    addStep(r, QStringLiteral("credentials_permissions"), true,
            QStringLiteral("0600 root:root"));

    const QString unc = QStringLiteral("//%1/%2").arg(host, share);
    MountInfo before = readMount(r.mountpoint);
        const bool sameSource = before.present
        && before.fstype == QLatin1String("cifs")
        && (before.source.compare(unc, Qt::CaseInsensitive) == 0
            || before.source.contains(share, Qt::CaseInsensitive));

    // Un montage deja en place mais dans le MAUVAIS mode (ro alors qu'on veut rw, ou
    // l'inverse) doit etre remonte : sinon re-pousser une source pour la rendre
    // qualifiable ne changerait rien tant que le point reste monte en lecture seule.
    const bool modeMatches = before.present && (before.writable() == writable);

    bool remounted = false;
    if (!(sameSource && credsUnchanged && dirIsReadable(r.mountpoint) && modeMatches)) {
        if (before.present) {
            const CmdResult um = run(QStringLiteral("umount"), {r.mountpoint}, 15000);
            if (!um.ok && readMount(r.mountpoint).present) {
                addStep(r, QStringLiteral("cifs_unmounted"), false, um.output);
                return fail(r, QStringLiteral("umount_failed"),
                            QStringLiteral("could not unmount %1 before remounting: %2")
                                .arg(r.mountpoint, um.output));
            }
        }

        // Test reel : PAS de nofail, sinon mount peut "reussir" sur un dossier vide.
        const QString mode = writable ? QStringLiteral("rw") : QStringLiteral("ro");
        // soft + echo_interval court : echec rapide si la source s'endort (voir fstabLine).
        const QString options = QStringLiteral(
            "%4,uid=%1,gid=%2,credentials=%3,iocharset=utf8,vers=3.0,soft,echo_interval=10")
            .arg(g_fileUid).arg(g_fileGid).arg(r.credentials).arg(mode);
        const CmdResult mounted = run(QStringLiteral("mount"), {
            QStringLiteral("-t"), QStringLiteral("cifs"), unc, r.mountpoint,
            QStringLiteral("-o"), options});
        if (!mounted.ok) {
            // mount.cifs n'imprime que « mount error(13): Permission denied » : le
            // VRAI motif (STATUS_LOGON_FAILURE d'un mauvais mot de passe,
            // STATUS_ACCESS_DENIED d'un refus d'ACL...) ne vit que dans le journal
            // noyau. Sans lui, un mauvais mot de passe retombait sur un echec
            // generique et l'etape « authentification » s'affichait OK a tort.
            // On lit donc les dernieres lignes CIFS de dmesg (helper privilegie)
            // et on classe sur le motif reel. Si dmesg echoue, on retombe sur la
            // sortie de mount : pas de regression.
            QString diag = mounted.output;
            const CmdResult klog = run(QStringLiteral("dmesg"), {}, 5000);
            if (klog.ok) {
                const QStringList lines = klog.output.split(QLatin1Char('\n'));
                QStringList cifs;
                for (int i = lines.size() - 1; i >= 0 && cifs.size() < 12; --i)
                    if (lines.at(i).contains(QLatin1String("CIFS"), Qt::CaseInsensitive))
                        cifs.prepend(lines.at(i));
                if (!cifs.isEmpty())
                    diag += QLatin1Char('\n') + cifs.join(QLatin1Char('\n'));
            }
            const QString code = classifyMountError(diag);
            const bool authStepOk = code != QLatin1String("auth_failed")
                                    && code != QLatin1String("account_locked");
            addStep(r, QStringLiteral("smb_auth"), authStepOk, diag);
            addStep(r, QStringLiteral("cifs_mounted"), false, mounted.output);
            return fail(r, code, humanFor(code, diag));
        }
        remounted = true;
    }
    addStep(r, QStringLiteral("smb_auth"), true);

    const MountInfo after = readMount(r.mountpoint);
    if (!after.present || after.fstype != QLatin1String("cifs")) {
        addStep(r, QStringLiteral("cifs_mounted"), false,
                QStringLiteral("mount point exists but no CIFS filesystem is mounted there"));
        return fail(r, QStringLiteral("cifs_mount_failed"),
                    QStringLiteral("Mount point exists but no CIFS filesystem is mounted there."));
    }
    addStep(r, QStringLiteral("cifs_mounted"), true, after.source);

    if (!dirIsReadable(r.mountpoint)) {
        addStep(r, QStringLiteral("share_readable"), false, r.mountpoint);
        if (remounted)
            run(QStringLiteral("umount"), {r.mountpoint}, 15000);
        return fail(r, QStringLiteral("share_unreadable"),
                    QStringLiteral("share is mounted but unreadable (%1)").arg(r.mountpoint));
    }
    addStep(r, QStringLiteral("share_readable"), true);

    // Source qualifiable : l'ecriture doit VRAIMENT passer (au-dela du mode rw du
    // montage, le partage Windows peut refuser l'ecriture a ce compte). On cree puis
    // efface un fichier temoin : echouer ici donne un message clair tout de suite,
    // plutot qu'un echec d'enregistrement de contexte plus tard cote PhotoHub.
    if (writable) {
        const QString probe = QDir(r.mountpoint).filePath(QStringLiteral(".morfphoto-write-test"));
        QFile wf(probe);
        bool wok = wf.open(QIODevice::WriteOnly | QIODevice::Truncate);
        if (wok) {
            wok = wf.write("ok") == 2;
            wf.close();
            QFile::remove(probe);
        }
        if (!wok) {
            addStep(r, QStringLiteral("share_writable"), false, r.mountpoint);
            if (remounted)
                run(QStringLiteral("umount"), {r.mountpoint}, 15000);
            return fail(r, QStringLiteral("share_not_writable"),
                        QStringLiteral(
                            "Le partage est monte mais l'ecriture est refusee. La qualification "
                            "exige d'ecrire le fichier .morfphoto.json a cote des photos : "
                            "autorisez l'ecriture pour ce compte cote partage Windows, ou "
                            "declarez cette source en lecture seule (non qualifiable)."));
        }
        addStep(r, QStringLiteral("share_writable"), true);
    }

    bool fstabChanged = false;
    if (!ensureFstab(host, share, r.mountpoint, r.credentials, writable, &fstabChanged)) {
        addStep(r, QStringLiteral("fstab_configured"), false,
                QString::fromLatin1(kFstab));
        return fail(r, QStringLiteral("fstab_failed"),
                    QStringLiteral("could not update /etc/fstab (this source only)"));
    }
    if (fstabChanged)
        run(QStringLiteral("systemctl"), {QStringLiteral("daemon-reload")}, 20000);
    addStep(r, QStringLiteral("fstab_configured"), true);

    bool jsonChanged = false;
    QString jsonErr;
    if (!addRootToConfig(r.mountpoint, &jsonChanged, &jsonErr)) {
        addStep(r, QStringLiteral("root_added"), false, jsonErr);
        return fail(r, jsonErr.contains(QLatin1String("invalide"))
                        ? QStringLiteral("json_invalid")
                        : QStringLiteral("json_failed"),
                    jsonErr);
    }
    addStep(r, QStringLiteral("root_added"), true, r.mountpoint);
    addStep(r, QStringLiteral("json_valid"), true,
            QString::fromLatin1(kConfigJson));

    r.ok = true;
    r.restartNeeded = jsonChanged;
    r.alreadyConfigured = !remounted && !fstabChanged && !jsonChanged && credsUnchanged;
    r.code = r.alreadyConfigured ? QStringLiteral("already_configured")
                                 : QStringLiteral("ok");
    r.message = r.alreadyConfigured
        ? QStringLiteral("configuration is already working")
        : QStringLiteral("share mounted and root registered");
    return emitReport(r, 0);
}

int doUnmount(const QString& mountpoint) {
    Report r;
    r.mountpoint = mountpoint;
    const CmdResult um = run(QStringLiteral("umount"), {mountpoint}, 15000);
    // Echec = encore monte (un point deja demonte n'est pas une erreur). Arret AVANT de
    // retirer la ligne fstab : sinon le montage vivant n'aurait plus de trace de config.
    if (!um.ok && readMount(mountpoint).present) {
        addStep(r, QStringLiteral("cifs_unmounted"), false, um.output);
        return fail(r, QStringLiteral("umount_failed"),
                    QStringLiteral("could not unmount %1: %2").arg(mountpoint, um.output));
    }
    addStep(r, QStringLiteral("cifs_unmounted"), true);

    QFile f(QString::fromLatin1(kFstab));
    if (!f.open(QIODevice::ReadOnly)) {
        addStep(r, QStringLiteral("fstab_configured"), false, QString::fromLatin1(kFstab));
        return fail(r, QStringLiteral("fstab_failed"),
                    QStringLiteral("could not read /etc/fstab"));
    }
    QList<QByteArray> lines = f.readAll().split('\n');
    f.close();
    if (!lines.isEmpty() && lines.last().isEmpty())
        lines.removeLast();
    const QByteArray needle = QStringLiteral(" %1 ").arg(mountpoint).toUtf8();
    QByteArray kept;
    for (const QByteArray& l : lines) {
        if (l.contains(needle))
            continue;
        kept += l;
        kept += '\n';
    }
    mode_t mode = 0644;
    uid_t uid = 0;
    gid_t gid = 0;
    existingOwnerAndMode(QString::fromLatin1(kFstab), &mode, &uid, &gid);
    if (!writeFileAtomic(QString::fromLatin1(kFstab), kept, mode, uid, gid)) {
        addStep(r, QStringLiteral("fstab_configured"), false, QString::fromLatin1(kFstab));
        return fail(r, QStringLiteral("fstab_failed"),
                    QStringLiteral("could not update /etc/fstab"));
    }
    r.ok = true;
    r.code = QStringLiteral("ok");
    return emitReport(r, 0);
}

int doRestart() {
    Report r;
    const CmdResult restarted = run(QStringLiteral("systemctl"),
                                    {QStringLiteral("restart"), QStringLiteral("morfphoto")},
                                    60000);
    if (!restarted.ok) {
        addStep(r, QStringLiteral("service_restarted"), false, restarted.output);
        return fail(r, QStringLiteral("restart_failed"),
                    QStringLiteral("could not restart morfphoto: %1")
                        .arg(restarted.output));
    }
    const CmdResult active = run(QStringLiteral("systemctl"),
                                 {QStringLiteral("is-active"), QStringLiteral("morfphoto")},
                                 15000);
    const QString state = active.output.trimmed();
    if (state != QLatin1String("active")) {
        addStep(r, QStringLiteral("service_restarted"), true);
        addStep(r, QStringLiteral("service_active"), false, state);
        return fail(r, QStringLiteral("restart_failed"),
                    QStringLiteral("morfphoto restarted but is not active (%1)").arg(state));
    }
    addStep(r, QStringLiteral("service_restarted"), true);
    addStep(r, QStringLiteral("service_active"), true, state);
    r.ok = true;
    r.code = QStringLiteral("ok");
    return emitReport(r, 0);
}

bool takeRealRoot() {
    g_fileUid = ::getuid();
    g_fileGid = ::getgid();
    return ::setgid(0) == 0 && ::setuid(0) == 0;
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication::setSetuidAllowed(true);
    QCoreApplication app(argc, argv);
#ifndef Q_OS_UNIX
    return refuse(QStringLiteral("the privileged helper is available only on Linux"));
#else
    if (geteuid() != 0)
        return refuse(QStringLiteral("root privileges required"));
    // mount.cifs teste getuid() (UID reel), pas geteuid(). Un binaire setuid
    // a euid=0 mais uid=compte du service : sans setuid(0), le premier montage
    // echoue ("no match ... /etc/fstab") alors que l'auth SMB a deja reussi.
    if (!takeRealRoot())
        return refuse(QStringLiteral(
            "impossible de prendre l'identite root reelle (setuid/setgid)"));
    const QStringList args = app.arguments();

    static const QRegularExpression kHost(
        QRegularExpression::anchoredPattern(QStringLiteral("[A-Za-z0-9._-]+")));
    static const QRegularExpression kShare(
        QRegularExpression::anchoredPattern(QStringLiteral("[A-Za-z0-9._$-]+")));

    if ((args.size() == 5 || args.size() == 6) && args.at(1) == QStringLiteral("mount")) {
        const QString host  = args.at(2);
        const QString share = args.at(3);
        const QString slug  = args.at(4);
        if (!kHost.match(host).hasMatch())
            return refuse(QStringLiteral("invalid host"));
        if (!kShare.match(share).hasMatch())
            return refuse(QStringLiteral("invalid share"));
        if (!morfphoto::isValidSourceSlug(slug))
            return refuse(QStringLiteral("invalid machine identifier"));
        // 6e argument optionnel : mode "rw" (source qualifiable) ou "ro" (defaut,
        // retro-compatible avec un module plus ancien qui n'envoie que 5 arguments).
        bool writable = false;
        if (args.size() == 6) {
            const QString mode = args.at(5);
            if (mode == QLatin1String("rw"))
                writable = true;
            else if (mode == QLatin1String("ro"))
                writable = false;
            else
                return refuse(QStringLiteral("invalid mount mode (rw|ro)"));
        }
        return doMount(host, share, slug, writable);
    }

    if (args.size() == 3 && args.at(1) == QStringLiteral("unmount")) {
        const QString mountpoint = args.at(2);
        if (!morfphoto::isManagedMountpoint(mountpoint))
            return refuse(QStringLiteral("mount point must be under /mnt/photos_*"));
        return doUnmount(mountpoint);
    }

    if (args.size() == 2 && args.at(1) == QStringLiteral("probe")) {
        Report r;
        r.ok = true;
        r.code = QStringLiteral("probe_ok");
        r.message = QStringLiteral("privileged helper can start");
        addStep(r, QStringLiteral("helper_startable"), true);
        addStep(r, QStringLiteral("real_root"), true);
        return emitReport(r, 0);
    }

    if (args.size() == 2 && args.at(1) == QStringLiteral("restart-service"))
        return doRestart();

    return refuse(QStringLiteral(
        "usage : probe | mount <host> <share> <slug> [rw|ro] | unmount <mountpoint> "
        "| restart-service"));
#endif
}
