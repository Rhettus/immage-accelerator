/*
 * Headless smoke tests for file classification, scope enforcement, EXIF
 * mapping, incremental indexing, and the loopback HTTP API. Fixtures run
 * without ExifTool. Build with MORFPHOTO_BUILD_SMOKE and run with CTest.
 */

#include <cstdio>
#include <algorithm>
#include <functional>
#include <QRegularExpression>
#include <QSet>
#include <limits>
#include <QMap>
#include <QSqlDatabase>
#include <QSqlQuery>

#include <QCoreApplication>
#include <QtEndian>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QImageIOHandler>
#include <QImageWriter>
#include <QDateTime>
#include <QJsonObject>
#include <QJsonArray>
#include <QVariantMap>
#include <QEventLoop>
#include <QTimer>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QUrl>
#include <QTcpServer>
#include <QTcpSocket>

#include "morfphoto/PhotoScanner.h"
#include "morfphoto/PhotoModule.h"
#include "morfphoto/HttpServer.h"
#include "morfphoto/ModuleRegistry.h"
#include "morfphoto/FolderWatcher.h"
#include "morfphoto/PhotoRepository.h"
#include "morfphoto/PhotoSchema.h"
#include "morfphoto/ExifExtractor.h"
#include "morfphoto/LibraryMetadata.h"
#include "morfphoto/Indexer.h"
#include "morfphoto/ContextFile.h"
#include "morfphoto/SmbSourceNaming.h"
#include "morfphoto/OriginCheck.h"
#include "morfphoto/ApiAuth.h"

using namespace morfphoto;

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::printf("FAIL: %s\n", msg); ++failures; } \
                              else { std::printf("ok  : %s\n", msg); } } while (0)

static QString nowIso() { return QDateTime::currentDateTimeUtc().toString(Qt::ISODate); }

static void writeBytes(const QString& path, int n) {
    QFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        f.write(QByteArray(n, 'x'));
        f.close();
    }
}

static int lastRunInt(PhotoRepository& repo, const char* key) {
    return repo.latestRun(nullptr).value(QLatin1String(key)).toInt();
}

// Cursor after every entry in the snapshot (see README).
static constexpr qint64 kAfterAll = std::numeric_limits<qint64>::max();

static qint64 feedHighWater(PhotoRepository& repo) {
    QString id;
    qint64 hw = -1;
    repo.changeState(&id, &hw);
    return hw;
}

// Read all pages from the cursor and call between after each page to allow
// concurrent writes. Apply every {seq, state} entry in order by ID.
struct FeedEntry { qint64 seq = 0; QString state; QString path; };
static QMap<qint64, FeedEntry> drainFeed(PhotoRepository& repo, qint64 seq, qint64 id, int limit,
                                         const std::function<void()>& between = {},
                                         int* pages = nullptr, bool* orderOk = nullptr,
                                         QJsonObject* last = nullptr) {
    QMap<qint64, FeedEntry> out;
    qint64 prevSeq = seq, prevId = id;
    if (pages) *pages = 0;
    if (orderOk) *orderOk = true;
    for (int guard = 0; guard < 1000; ++guard) {
        const QJsonObject page = repo.libraryChanges(seq, id, limit);
        if (pages) ++*pages;
        if (last) *last = page;
        for (const QJsonValue& v : page.value(QStringLiteral("items")).toArray()) {
            const QJsonObject o = v.toObject();
            const qint64 s = o.value(QStringLiteral("seq")).toInteger();
            const qint64 i = o.value(QStringLiteral("id")).toInteger();
            if (orderOk && (s < prevSeq || (s == prevSeq && i <= prevId))) *orderOk = false;
            prevSeq = s; prevId = i;
            out[i] = {s, o.value(QStringLiteral("state")).toString(), o.value(QStringLiteral("path")).toString()};
        }
        if (between) between();
        const QJsonValue next = page.value(QStringLiteral("next"));
        if (!next.isObject())
            break;
        seq = next.toObject().value(QStringLiteral("seq")).toInteger();
        id = next.toObject().value(QStringLiteral("id")).toInteger();
    }
    return out;
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);

    const QString base = QDir::tempPath() + QStringLiteral("/morfphoto_smoke_%1")
                             .arg(QDateTime::currentMSecsSinceEpoch());
    QDir().mkpath(base + QStringLiteral("/photos/2024"));
    const QString photos = base + QStringLiteral("/photos");

    // --- 1) File classification and root constraints ---
    CHECK(fileTypeFor(QStringLiteral(".ARW")) == QLatin1String("raw"), ".ARW maps to raw regardless of case");
    CHECK(fileTypeFor(QStringLiteral(".jpg")) == QLatin1String("jpeg"), ".jpg maps to jpeg");
    CHECK(fileTypeFor(QStringLiteral(".xyz")) == QLatin1String("other"), "Unknown type maps to other");
    CHECK(isWithinRoots(photos + QStringLiteral("/2024/x.jpg"), {photos}), "Path under an allowed root is permitted");
    CHECK(!isWithinRoots(base + QStringLiteral("/autre/x.jpg"), {photos}), "Path outside allowed roots is rejected");
    CHECK(!isWithinRoots(photos + QStringLiteral("/../evasion.jpg"), {photos}), "'..' cannot escape its root");

    writeBytes(photos + QStringLiteral("/2024/a.jpg"), 100);
    writeBytes(photos + QStringLiteral("/2024/b.arw"), 200);
    writeBytes(photos + QStringLiteral("/2024/notes.txt"), 50);
    bool countDone = false;
    const qint64 nImg = countImageFiles(photos, true, {}, &countDone);
    CHECK(countDone && nImg == 2, "Initial count includes two images and skips notes.txt");

    // Canonical SMB identity maps hostname to slug, mount point, and credentials.
    CHECK(hostnameSlug(QStringLiteral("ASUS-DEV")) == QLatin1String("asus-dev"),
          "ASUS-DEV normalizes to asus-dev");
    CHECK(hostnameSlug(QStringLiteral("PC-FRED")) == QLatin1String("pc-fred"),
          "PC-FRED normalizes to pc-fred");
    CHECK(mountpointForSlug(QStringLiteral("asus-dev"))
              == QLatin1String("/mnt/photos_asus-dev"),
          "Mount point uses /mnt/photos_<slug>");
    CHECK(credentialsPathForSlug(QStringLiteral("pc-fred"))
              == QLatin1String("/etc/morfsystem/smb-photos-pc-fred.cred"),
          "Credentials are stored per machine");
    CHECK(looksLikeIpv4(QStringLiteral("192.168.1.39")), "Recognizes IPv4");
    CHECK(!looksLikeIpv4(QStringLiteral("ASUS-DEV")), "A hostname does not count as IPv4");
    CHECK(isNewConventionMountpoint(QStringLiteral("/mnt/photos_asus-dev")),
          "Recognizes new photos_ naming convention");
    CHECK(!isNewConventionMountpoint(QStringLiteral("/mnt/photos")),
          "Reject generic /mnt/photos for a new source");

    // Probe local paths to test accessibility deterministically.
    CHECK(probeAccessible(photos, 1000), "Probe reports existing folder as accessible");
    CHECK(!probeAccessible(base + QStringLiteral("/inexistant"), 200),
          "Probe reports missing path as unavailable");

    // --- 2) EXIF mapping with a fixed JSON fixture ---
    const QString json = QStringLiteral(
        "[{\"SourceFile\":\"x\",\"DateTimeOriginal\":\"2017-02-11 22:18:38\","
        "\"Make\":\"NIKON\",\"Model\":\"NIKON D7200\",\"LensModel\":\"18-105\","
        "\"FocalLength\":30.0,\"FNumber\":7.1,\"ExposureTime\":0.0166,"
        "\"ShutterSpeed\":\"1/60\",\"ISO\":3200,\"ImageWidth\":160,\"ImageHeight\":120,"
        "\"RawImageWidth\":6048,\"RawImageHeight\":4024,\"ExifImageWidth\":6000,\"ExifImageHeight\":4000}]");
    QString mapErr;
    const ExifData d = ExifExtractor::mapTags(json, &mapErr);
    CHECK(mapErr.isEmpty() && d.ok, "mapTags succeeds");
    CHECK(d.focalLength.toDouble() == 30.0, "Preserve raw focal length (30)");
    CHECK(ExifExtractor::originalSize(d.raw, true) == QSize(6000, 4000),
          "RAW: prefer full-resolution EXIF dimensions");
    CHECK(ExifExtractor::originalSize(d.raw, false) == QSize(160, 120),
          "Raster: prefer container dimensions over EXIF");
    QJsonObject rawSizeTags = d.raw;
    rawSizeTags.remove(QStringLiteral("ExifImageHeight"));
    CHECK(ExifExtractor::originalSize(rawSizeTags, true) == QSize(6048, 4024),
          "RAW: use explicit RAW dimensions if EXIF pair is incomplete");
    rawSizeTags.remove(QStringLiteral("RawImageWidth"));
    CHECK(ExifExtractor::originalSize(rawSizeTags, true).isEmpty(),
          "RAW: dimensions are unknown if only a preview was measured");
    CHECK(d.shutterSpeed.toString() == QLatin1String("1/60"), "Preserve readable shutter speed");
    CHECK(d.shutterSpeedS.toDouble() == 0.0166, "Preserve numeric shutter speed");
    CHECK(d.cameraModel.toString() == QLatin1String("NIKON D7200"), "Map camera model");
    CHECK(!d.raw.contains(QStringLiteral("SourceFile")), "raw_exif excludes SourceFile");
    QString errCase;
    const ExifData de = ExifExtractor::mapTags(
        QStringLiteral("[{\"SourceFile\":\"x\",\"Error\":\"boom\"}]"), &errCase);
    CHECK(!de.ok && !errCase.isEmpty(), "mapTags reports Error and marks result unsuccessful");

    // --- 3) Indexing lifecycle without ExifTool ---

    PhotoRepository repo(QStringLiteral("smoke:main"));
    CHECK(repo.open(base + QStringLiteral("/db.sqlite")), "Open database and apply migrations");
    const int fid = repo.addFolder(photos, photos, QVariant(), true, false, QVariant(), nowIso());
    CHECK(fid > 0, "addFolder");

    Indexer idx(&repo, nullptr, {photos});
    IndexProgress lastProg;
    idx.setProgressCallback([&](const IndexProgress& p) { lastProg = p; });
    CHECK(idx.run(IndexMode::Full, {}, QStringLiteral("cli")) > 0, "Full indexing pass");
    CHECK(lastProg.filesTotal == 2, "Progress reports total files listed");
    CHECK(lastProg.filesSeen == 2, "Progress reports all files seen");
    CHECK(lastProg.filesTotalFinal, "Progress finalizes the total at the end");
    CHECK(lastProg.phase == QLatin1String("indexing"), "Progress ends in indexing phase");
    CHECK(repo.summary().value(QStringLiteral("files_present")).toInt() == 2,
          "Index two images and skip notes.txt");

    idx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
    CHECK(lastRunInt(repo, "files_new") == 0 && lastRunInt(repo, "files_updated") == 0,
          "An unchanged incremental pass does no work");

    writeBytes(photos + QStringLiteral("/2024/a.jpg"), 250);   // Change the file size.
    idx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
    CHECK(lastRunInt(repo, "files_updated") == 1, "Modified file produces one update");

    QFile::remove(photos + QStringLiteral("/2024/b.arw"));
    idx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
    CHECK(lastRunInt(repo, "files_missing") == 1, "Disappeared file becomes missing");
    QVariantMap fMissing; fMissing["state"] = QStringLiteral("missing");
    CHECK(repo.listPhotos(fMissing, 1, 10).value(QStringLiteral("total")).toInt() == 1,
          "Retain the missing file's row");

    writeBytes(photos + QStringLiteral("/2024/b.arw"), 200);   // Restore the original file.
    idx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
    CHECK(repo.summary().value(QStringLiteral("files_present")).toInt() == 2,
          "Returning file becomes present");

    // Out-of-root selections are rejected and logged.
    QDir().mkpath(base + QStringLiteral("/autre"));
    writeBytes(base + QStringLiteral("/autre/secret.jpg"), 100);
    const int fidBad = repo.addFolder(base + QStringLiteral("/autre"), photos, QVariant(), true, false, QVariant(), nowIso());
    idx.run(IndexMode::Full, {fidBad}, QStringLiteral("cli"));
    CHECK(lastRunInt(repo, "errors_count") >= 1, "Log a selection outside allowed roots");
    CHECK(repo.summary().value(QStringLiteral("files_present")).toInt() == 2,
          "Index nothing outside the root");

    // Soft deletion sets files to deleted and preserves history.
    repo.softDeleteFolder(fid, nowIso());
    CHECK(repo.summary().value(QStringLiteral("files_present")).toInt() == 0,
          "Soft deletion leaves no present files");
    CHECK(repo.summary().value(QStringLiteral("files_total")).toInt() >= 2,
          "Soft deletion preserves row history");

    // deleted_at exposes the selection as removed in the JSON detail.
    bool wasDeleted = false;
    (void)repo.folderIdByPath(photos, &wasDeleted);
    CHECK(wasDeleted, "Soft deletion sets deleted_at");

    // Restoration resumes monitoring and the next pass revives files.
    repo.restoreFolder(fid);
    bool stillDeleted = true;
    (void)repo.folderIdByPath(photos, &stillDeleted);
    CHECK(!stillDeleted, "Restoration clears deleted_at");
    idx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
    CHECK(repo.summary().value(QStringLiteral("files_present")).toInt() == 2,
          "Restoration revives files as present");

    // --- 3b) Columnar analytics export with dictionaries ---
    {
        const QJsonObject ds = repo.photoDataset();
        CHECK(ds.value(QStringLiteral("count")).toInt() == 2,
              "Dataset exports two present photos");
        const QJsonObject cols = ds.value(QStringLiteral("columns")).toObject();
        CHECK(cols.value(QStringLiteral("taken_at")).toArray().size() == 2,
              "Dataset taken_at count matches photo count");
        CHECK(cols.value(QStringLiteral("folder_id")).toArray().size() == 2,
              "Dataset folder_id count matches photo count");
        // Without an extractor, EXIF columns are NULL and string dictionaries are empty.
        CHECK(cols.value(QStringLiteral("iso")).toArray().at(0).isNull(),
              "Missing EXIF remains null in the dataset");
        CHECK(cols.value(QStringLiteral("camera")).toArray().at(0).isNull(),
              "Missing camera has null dictionary index");
        CHECK(ds.value(QStringLiteral("dictionaries")).toObject()
                .value(QStringLiteral("camera")).toArray().isEmpty(),
              "Camera dictionary is empty without EXIF");
        // The scan supplies file_type and the dataset stores it in a dictionary.
        CHECK(!cols.value(QStringLiteral("file_type")).toArray().at(0).isNull(),
              "Present file_type has a non-null index");
        // Folder IDs map to labels for filtering and display.
        const QJsonObject folders = ds.value(QStringLiteral("folders")).toObject();
        CHECK(folders.value(QString::number(fid)).toString() == photos,
              "Dataset folders maps folder IDs to paths");

        // Fingerprints align with photos and distinguish different files.
        // Cross-source analytics uses them to deduplicate copies.
        const QJsonArray fp = cols.value(QStringLiteral("fingerprint")).toArray();
        CHECK(fp.size() == 2, "Dataset fingerprint count matches photo count");
        CHECK(!fp.at(0).toString().isEmpty() && !fp.at(1).toString().isEmpty(),
              "Dataset fingerprints are nonempty");
        CHECK(fp.at(0).toString() != fp.at(1).toString(),
              "Distinct files have distinct fingerprints");
    }

    // --- 4) Unavailable sources ---
    // Make the simulated remote root inaccessible after indexing. The next
    // pass should stop without marking any file missing.
    const QString net = base + QStringLiteral("/net");   // Simulated network root
    QDir().mkpath(net);
    writeBytes(net + QStringLiteral("/x.jpg"), 100);
    writeBytes(net + QStringLiteral("/y.jpg"), 100);
    const int netFid = repo.addFolder(net, net, QVariant(), true, false, QVariant(), nowIso());
    // Use a dedicated indexer and a short probe timeout.
    Indexer netIdx(&repo, nullptr, {net}, 300);
    netIdx.run(IndexMode::Full, {netFid}, QStringLiteral("cli"));
    CHECK(lastRunInt(repo, "files_new") == 2, "Source: index two initial files");
    CHECK(repo.latestRun(nullptr).value(QStringLiteral("state")).toString()
              == QLatin1String("done"), "Source: finish the first pass with done");

    // Simulate an inaccessible share.
    QDir(net).removeRecursively();
    netIdx.run(IndexMode::Incremental, {netFid}, QStringLiteral("cli"));
    CHECK(lastRunInt(repo, "files_missing") == 0,
          "Losing a source leaves existing files present");
    CHECK(lastRunInt(repo, "files_unavailable") >= 1,
          "Losing a source counts its selection as unavailable");
    CHECK(repo.latestRun(nullptr).value(QStringLiteral("state")).toString()
              == QLatin1String("interrupted"),
          "Losing a source interrupts the pass");
    QVariantMap fNet; fNet["folder"] = netFid; fNet["state"] = QStringLiteral("present");
    CHECK(repo.listPhotos(fNet, 1, 10).value(QStringLiteral("total")).toInt() == 2,
          "Losing a source preserves indexed files");

    // Restore access for the next pass.
    QDir().mkpath(net);
    writeBytes(net + QStringLiteral("/x.jpg"), 100);
    writeBytes(net + QStringLiteral("/y.jpg"), 100);
    netIdx.run(IndexMode::Incremental, {netFid}, QStringLiteral("cli"));
    CHECK(repo.latestRun(nullptr).value(QStringLiteral("state")).toString()
              == QLatin1String("done"), "Returning source completes the next pass normally");

    // --- 5) Removable media ---
    // Index a simulated CD, then eject it while leaving an empty mount point.
    // Its files must remain present and available to analytics.
    const QString cd = base + QStringLiteral("/cd");   // CD mount point
    QDir().mkpath(cd);
    writeBytes(cd + QStringLiteral("/p1.jpg"), 100);
    writeBytes(cd + QStringLiteral("/p2.arw"), 100);
    // Select the CD mount point itself and mark it removable.
    const int cdFid = repo.addFolder(cd, cd, QVariant(QStringLiteral("Archive CD")),
                                     true, true, QVariant(QStringLiteral("PHOTOS-2015")), nowIso());
    CHECK(cdFid > 0, "Add a removable CD folder");
    Indexer cdIdx(&repo, nullptr, {cd}, 300);
    cdIdx.run(IndexMode::Full, {cdFid}, QStringLiteral("cli"));
    QVariantMap fCdPresent; fCdPresent["folder"] = cdFid; fCdPresent["state"] = QStringLiteral("present");
    CHECK(repo.listPhotos(fCdPresent, 1, 10).value(QStringLiteral("total")).toInt() == 2,
          "Index two photos from the CD");

    // The selection exposes the volume label for identifying the disk.
    {
        bool foundCd = false;
        const QJsonArray fdet = repo.listFoldersDetail();
        for (const QJsonValue& v : fdet) {
            const QJsonObject o = v.toObject();
            if (o.value(QStringLiteral("id")).toInt() == cdFid) {
                foundCd = o.value(QStringLiteral("removable")).toInt() == 1 &&
                          o.value(QStringLiteral("volume_label")).toString() == QLatin1String("PHOTOS-2015");
            }
        }
        CHECK(foundCd, "CD details expose removable=1 and volume_label");
    }

    // Simulate ejection by removing every file and leaving the mount point.
    QFile::remove(cd + QStringLiteral("/p1.jpg"));
    QFile::remove(cd + QStringLiteral("/p2.arw"));
    cdIdx.run(IndexMode::Incremental, {cdFid}, QStringLiteral("cli"));
    CHECK(lastRunInt(repo, "files_missing") == 0,
          "Ejecting the CD and leaving an empty mount keeps files present");
    CHECK(repo.listPhotos(fCdPresent, 1, 10).value(QStringLiteral("total")).toInt() == 2,
          "Both CD photos remain present for analytics after ejection");

    // Reopen the database to simulate a restart with the media still absent.
    repo.close();
    PhotoRepository repo2(QStringLiteral("smoke:reboot"));
    CHECK(repo2.open(base + QStringLiteral("/db.sqlite")), "Reopen the database to simulate a restart");
    CHECK(repo2.listPhotos(fCdPresent, 1, 10).value(QStringLiteral("total")).toInt() == 2,
          "Both CD photos remain present after restart");

    // --- 6) Analytics exclusion preserves index rows ---
    const int dsBefore = repo2.photoDataset().value(QStringLiteral("count")).toInt();
    repo2.setFolderAnalyticsExcluded(cdFid, true);
    const int dsExcluded = repo2.photoDataset().value(QStringLiteral("count")).toInt();
    CHECK(dsExcluded == dsBefore - 2,
          "Analytics exclusion removes both CD photos from the dataset");
    CHECK(repo2.listPhotos(fCdPresent, 1, 10).value(QStringLiteral("total")).toInt() == 2,
          "Analytics exclusion preserves indexed files");
    repo2.setFolderAnalyticsExcluded(cdFid, false);
    CHECK(repo2.photoDataset().value(QStringLiteral("count")).toInt() == dsBefore,
          "Undoing the exclusion restores the original dataset");

    // --- 7) Permanent purge ---
    const int purged = repo2.purgeFolder(cdFid);
    CHECK(purged == 2, "Purging the CD folder removes two files");
    CHECK(repo2.listPhotos(fCdPresent, 1, 10).value(QStringLiteral("total")).toInt() == 0,
          "Purging a folder removes its file rows");
    {
        bool cdGone = true;
        (void)repo2.folderIdByPath(cd, nullptr);
        for (const QJsonValue& v : repo2.listFoldersDetail())
            if (v.toObject().value(QStringLiteral("id")).toInt() == cdFid) cdGone = false;
        CHECK(cdGone, "Purging a folder removes the selection");
    }
    // Full purge clears domain data.
    repo2.purgeAll();
    CHECK(repo2.summary().value(QStringLiteral("files_total")).toInt() == 0 &&
          repo2.listFoldersDetail().isEmpty(),
          "Full purge clears files and selections");

    // --- 8) Photographic context per folder (morfphoto-context/2) ---
    // Cover parsing, the four reference cases, discovery, the dataset join,
    // and idempotence with an unchanged mtime.
    {
        auto parseCtx = [](const char* json) { return ContextFile::parse(QByteArray(json)); };

        // 8a) Four reference cases cover the two dimensions.
        const FolderContext zoo = parseCtx(
            "{\"schema\":2,\"context\":\"LIBRE\",\"subject\":\"ANIMAUX\",\"motif\":\"Zoo\"}");
        CHECK(zoo.status == QLatin1String("ok")
              && zoo.context.toString() == QLatin1String("LIBRE")
              && zoo.subject.toString() == QLatin1String("ANIMAUX"),
              "Context: zoo is LIBRE and ANIMAUX");

        const FolderContext cig = parseCtx(
            "{\"schema\":2,\"context\":\"SPECIALISEE\",\"subject\":\"ANIMAUX\",\"motif\":\"Cigognes\"}");
        CHECK(cig.status == QLatin1String("ok")
              && cig.context.toString() == QLatin1String("SPECIALISEE")
              && cig.subject.toString() == QLatin1String("ANIMAUX"),
              "Context: storks are SPECIALISEE and ANIMAUX");

        const FolderContext mar = parseCtx(
            "{\"schema\":2,\"context\":\"EVENEMENT\",\"subject\":\"PERSONNES\","
            "\"motif\":\"Demande en mariage\"}");
        CHECK(mar.status == QLatin1String("ok")
              && mar.context.toString() == QLatin1String("EVENEMENT")
              && mar.subject.toString() == QLatin1String("PERSONNES"),
              "Context: marriage proposal is EVENEMENT and PERSONNES");

        const FolderContext bal = parseCtx(
            "{\"schema\":2,\"context\":\"DECOUVERTE\",\"subject\":\"GENERAL\"}");
        CHECK(bal.status == QLatin1String("ok")
              && bal.context.toString() == QLatin1String("DECOUVERTE")
              && bal.subject.toString() == QLatin1String("GENERAL"),
              "Context: walk is DECOUVERTE and GENERAL");

        // INCONNU is an explicit qualified value.
        const FolderContext inc = parseCtx(
            "{\"schema\":2,\"context\":\"INCONNU\",\"subject\":\"GENERAL\"}");
        CHECK(inc.status == QLatin1String("ok")
              && inc.context.toString() == QLatin1String("INCONNU"),
              "Context: INCONNU is explicitly qualified");

        // Invalid files remain diagnosable and never block indexing.
        CHECK(parseCtx("{ pas du json").status == QLatin1String("invalid"),
              "Context: malformed JSON is invalid");
        CHECK(parseCtx("{\"context\":\"LIBRE\",\"subject\":\"GENERAL\"}").status
                  == QLatin1String("invalid"),
              "Context: missing schema is invalid");
        CHECK(parseCtx("{\"schema\":2,\"context\":\"LIBRE\"}").status == QLatin1String("invalid"),
              "Context: v2 requires subject");

        // Preserve and flag values outside the vocabulary.
        const FolderContext unk = parseCtx(
            "{\"schema\":2,\"context\":\"FETE\",\"subject\":\"GENERAL\"}");
        CHECK(unk.status == QLatin1String("ok")
              && unk.context.toString() == QLatin1String("FETE")
              && unk.warnings.contains(QStringLiteral("context_unknown")),
              "Context: preserve and flag values outside the vocabulary");

        // Trim whitespace and normalize case on read.
        const FolderContext low = parseCtx(
            "{\"schema\":2,\"context\":\" decouverte \",\"subject\":\"paysage\"}");
        CHECK(low.context.toString() == QLatin1String("DECOUVERTE")
              && low.subject.toString() == QLatin1String("PAYSAGE"),
              "Context: trim and uppercase on read");

        // 8b) Discover one qualified and one unqualified folder.
        const QString cbase = base + QStringLiteral("/ctx");
        const QString evDir  = cbase + QStringLiteral("/2026-09-01-demande");
        const QString zooDir = cbase + QStringLiteral("/2026-09-05-zoo");
        QDir().mkpath(evDir);
        QDir().mkpath(zooDir);
        writeBytes(evDir + QStringLiteral("/e1.jpg"), 100);
        writeBytes(zooDir + QStringLiteral("/z1.jpg"), 100);
        {
            QFile f(evDir + QStringLiteral("/.morfphoto.json"));
            if (f.open(QIODevice::WriteOnly)) {
                f.write("{\"schema\":2,\"context\":\"EVENEMENT\",\"subject\":\"PERSONNES\"}");
                f.close();
            }
        }
        // The zoo folder has no .morfphoto.json and remains unqualified.

        PhotoRepository crepo(QStringLiteral("smoke:ctx"));
        CHECK(crepo.open(cbase + QStringLiteral("/db.sqlite")),
              "Context: open and migrate database through v5");
        (void)crepo.addFolder(cbase, cbase, QVariant(), true, false, QVariant(), nowIso());
        Indexer cidx(&crepo, nullptr, {cbase});
        cidx.run(IndexMode::Full, {}, QStringLiteral("cli"));

        CHECK(crepo.getContext(evDir).value(QStringLiteral("status")).toString()
                  == QLatin1String("qualified"),
              "Context: folder with JSON is qualified");
        CHECK(crepo.getContext(evDir).value(QStringLiteral("context")).toString()
                  == QLatin1String("EVENEMENT"),
              "Context: read the value from disk");
        CHECK(crepo.getContext(zooDir).value(QStringLiteral("status")).toString()
                  == QLatin1String("unqualified"),
              "Context: absent JSON is unqualified and does not block indexing");

        // Dataset context includes EVENEMENT and null. Null is distinct from INCONNU.
        const QJsonObject cds  = crepo.photoDataset();
        const QJsonObject cc   = cds.value(QStringLiteral("columns")).toObject();
        const QJsonArray ctxCol = cc.value(QStringLiteral("context")).toArray();
        CHECK(ctxCol.size() == 2, "Context column aligns with both photos");
        int nNull = 0, nSet = 0;
        for (const QJsonValue& v : ctxCol) { if (v.isNull()) ++nNull; else ++nSet; }
        const QJsonArray ctxDict = cds.value(QStringLiteral("dictionaries")).toObject()
                                      .value(QStringLiteral("context")).toArray();
        CHECK(nNull == 1 && nSet == 1
              && ctxDict.contains(QJsonValue(QStringLiteral("EVENEMENT"))),
              "Context dataset has one EVENEMENT and one null");

        // listContexts returns both folders. The unqualified filter returns the zoo.
        CHECK(crepo.listContexts(QString()).size() == 2,
              "listContexts returns two photo folders");
        const QJsonArray unq = crepo.listContexts(QStringLiteral("unqualified"));
        CHECK(unq.size() == 1
              && unq.at(0).toObject().value(QStringLiteral("label")).toString()
                  == QLatin1String("2026-09-05-zoo"),
              "Context filter selects the unqualified zoo folder");

        // Unchanged mtime preserves context. Removing the JSON makes it unqualified.
        cidx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
        CHECK(crepo.getContext(evDir).value(QStringLiteral("status")).toString()
                  == QLatin1String("qualified"),
              "Context survives an idempotent second pass");
        QFile::remove(evDir + QStringLiteral("/.morfphoto.json"));
        cidx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
        CHECK(crepo.getContext(evDir).value(QStringLiteral("status")).toString()
                  == QLatin1String("unqualified"),
              "Removing JSON makes the folder unqualified again");
        crepo.close();
    }

#ifdef Q_OS_LINUX
    // --- 9) inotify scopes for folders and subtrees ---
    {
        const QString wdir = QDir::cleanPath(base + QStringLiteral("/watch"));
        const QString flat = QDir::cleanPath(base + QStringLiteral("/watch-flat"));
        QDir().mkpath(wdir + QStringLiteral("/old"));
        QDir().mkpath(flat + QStringLiteral("/sub"));
        FolderWatcher watcher(50, 1000);
        QVector<IndexScope> changed;
        QEventLoop loop;
        QObject::connect(&watcher, &FolderWatcher::scopesChanged, &loop,
                         [&](const QVector<IndexScope>& scopes) { changed = scopes; loop.quit(); });
        // Wait for a signal or timeout, then return the signaled scopes.
        auto waitChange = [&](int ms) {
            changed.clear();
            QTimer::singleShot(ms, &loop, &QEventLoop::quit);
            loop.exec();
            return changed;
        };
        watcher.setTargets({{7, wdir, true}, {8, flat, false}});
        CHECK(watcher.statusJson().value(QStringLiteral("state")).toString() == QLatin1String("active"),
              "inotify: monitoring is active");

        writeBytes(wdir + QStringLiteral("/n.jpg"), 10);
        CHECK(waitChange(2000) == (QVector<IndexScope>{{7, wdir, false}}),
              "inotify: a new photo yields a nonrecursive folder scope");
        writeBytes(wdir + QStringLiteral("/notes.txt"), 10);
        CHECK(waitChange(300).isEmpty(), "inotify: ignore a non-image file");
        QFile::rename(wdir + QStringLiteral("/n.jpg"), wdir + QStringLiteral("/m.jpg"));
        CHECK(waitChange(2000) == (QVector<IndexScope>{{7, wdir, false}}),
              "inotify: rename yields a folder scope");
        QFile::remove(wdir + QStringLiteral("/m.jpg"));
        CHECK(waitChange(2000) == (QVector<IndexScope>{{7, wdir, false}}),
              "inotify: deletion yields a folder scope");

        QDir().mkpath(wdir + QStringLiteral("/new"));
        CHECK(waitChange(2000) == (QVector<IndexScope>{{7, wdir + QStringLiteral("/new"), true}}),
              "inotify: new folder yields a recursive subfolder scope");
        writeBytes(wdir + QStringLiteral("/new/p.jpg"), 10);
        CHECK(waitChange(2000) == (QVector<IndexScope>{{7, wdir + QStringLiteral("/new"), false}}),
              "inotify: photo in a new folder yields a subfolder scope");

        QDir(wdir).rename(QStringLiteral("old"), QStringLiteral("renamed"));
        const QVector<IndexScope> renameScopes = waitChange(2000);
        CHECK(renameScopes.size() == 2
              && renameScopes.contains(IndexScope{7, wdir + QStringLiteral("/old"), true})
              && renameScopes.contains(IndexScope{7, wdir + QStringLiteral("/renamed"), true}),
              "inotify: folder rename yields old and new recursive scopes");
        writeBytes(wdir + QStringLiteral("/renamed/q.jpg"), 10);
        CHECK(waitChange(2000) == (QVector<IndexScope>{{7, wdir + QStringLiteral("/renamed"), false}}),
              "inotify: photo in a renamed folder yields a subfolder scope");

        QFile::remove(wdir + QStringLiteral("/renamed/q.jpg"));
        QDir(wdir).rmdir(QStringLiteral("renamed"));
        CHECK(waitChange(2000) == (QVector<IndexScope>{{7, wdir + QStringLiteral("/renamed"), true}}),
              "inotify: deleted subfolder yields a recursive subfolder scope");

        writeBytes(flat + QStringLiteral("/sub/x.jpg"), 10);
        CHECK(waitChange(300).isEmpty(), "inotify: nonrecursive selection ignores subfolders");
        writeBytes(flat + QStringLiteral("/y.jpg"), 10);
        CHECK(waitChange(2000) == (QVector<IndexScope>{{8, flat, false}}),
              "inotify: nonrecursive selection detects events in its own folder");
    }
#endif

    // --- Security checks for input validation ---
    // Qt's dollar anchor can match before a trailing newline. Reject it.
    CHECK(isValidSourceSlug(QStringLiteral("asus-dev")), "Accept a valid slug");
    CHECK(!isValidSourceSlug(QStringLiteral("asus-dev\n")), "Reject a slug with a trailing newline");
    CHECK(!isManagedMountpoint(QStringLiteral("/mnt/photos_asus\n")),
          "Reject a mount point with a trailing newline");
    CHECK(isManagedMountpoint(QStringLiteral("/mnt/photos_asus")), "Accept a managed mount point");
    CHECK(!isNewConventionMountpoint(QStringLiteral("/mnt/photos_a\n")),
          "Reject a new-style mount point with a trailing newline");

    // Match the stay_open marker only on its own line.
    {
        const QByteArray m = "{ready3}";
        CHECK(ExifExtractor::markerPos("[{}]\n{ready3}\n", m) == 5, "Recognize a marker on its own line");
        CHECK(ExifExtractor::markerPos("[{\"SourceFile\":\"/x/{ready3}.jpg\"}]\n", m) < 0,
              "Ignore a marker inside a filename");
        CHECK(ExifExtractor::markerPos("x\n{ready3}", m) < 0, "Wait for the marker's line ending");
        CHECK(ExifExtractor::markerPos("{ready3}\r\n", m) == 0, "Recognize a CRLF-terminated marker");
    }

    // --- 10) Library with EXIF and XMP ---
    {
        const QString baseDir = base;
        CHECK(decimalLabel(2.55, 1) == QLatin1String("2.5"), "Label: binary 2.55 rounds to 2.5");
        CHECK(decimalLabel(2.25, 1) == QLatin1String("2.3"), "Label: 2.25 rounds half up to 2.3");
        CHECK(decimalLabel(35.0, 0) == QLatin1String("35"), "Label: show 35 mm as an integer");
        CHECK(decimalLabel(2.0, 1) == QLatin1String("2"), "Label: show f/2 without decimals");
        CHECK(shutterLabel(0.004) == QLatin1String("1/250"), "Label: show fast shutter speed as a fraction");
        CHECK(shutterLabel(0.5) == QLatin1String("0.5s"), "Label: show slow shutter speed in seconds");

        const QByteArray ns =
            "xmlns:x=\"adobe:ns:meta/\" xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\" "
            "xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
            "xmlns:lr=\"http://ns.adobe.com/lightroom/1.0/\" xmlns:darktable=\"http://darktable.sf.net/\" "
            "xmlns:acdsee=\"http://ns.acdsee.com/iptc/1.0/\" "
            "xmlns:exif=\"http://ns.adobe.com/exif/1.0/\" xmlns:immage=\"https://github.com/Rhettus/immage/ns/1.0/\"";
        auto xmp = [&ns](const QByteArray& attributes, const QByteArray& body) {
            return "<x:xmpmeta " + ns + "><rdf:RDF><rdf:Description rdf:about=\"\" " + attributes + ">"
                   + body + "</rdf:Description></rdf:RDF></x:xmpmeta>";
        };
        const QByteArray bag =
            "<darktable:history><rdf:Seq><rdf:li darktable:num=\"0\"/></rdf:Seq></darktable:history>"
            "<darktable:colorlabels><rdf:Seq><rdf:li>0</rdf:li><rdf:li>3</rdf:li></rdf:Seq></darktable:colorlabels>"
            "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">Titre</rdf:li></rdf:Alt></dc:title>"
            "<dc:publisher><rdf:Bag><rdf:li>Studio</rdf:li></rdf:Bag></dc:publisher>"
            "<acdsee:notes>Notes de la version</acdsee:notes>"
            "<dc:subject><rdf:Bag><rdf:li>japan</rdf:li></rdf:Bag></dc:subject>"
            "<lr:hierarchicalSubject><rdf:Bag><rdf:li>travel|japan</rdf:li>"
            "<rdf:li>darktable|format|orf</rdf:li></rdf:Bag></lr:hierarchicalSubject>";
        const QByteArray edited = xmp(
            "xmp:Rating=\"4\" darktable:xmp_version=\"5\" darktable:history_auto_hash=\"a\" "
            "darktable:history_basic_hash=\"b\" darktable:history_current_hash=\"c\" "
            "exif:DateTimeOriginal=\"2023:02:19 17:52:53.000\" exif:GPSLatitude=\"48,30.0S\" "
            "exif:GPSLongitude=\"2,15.0E\"", bag);

        ExifData exifBase;
        exifBase.takenAt = QStringLiteral("2020-01-01 00:00:00");
        exifBase.rating = 1;
        exifBase.latitude = 10.0;
        exifBase.longitude = 20.0;
        exifBase.raw[QStringLiteral("Subject")] = QStringLiteral("embedded");

        const SidecarData data = parseSidecar(edited);
        CHECK(data.ok && !data.properties.contains(QStringLiteral("darktable:history")),
              "XMP: read sidecar and ignore edit history");
        const LibraryVersion v = mergeVersion(0, QStringLiteral("/x.xmp"), &data, exifBase);
        CHECK(v.rating == 4 && !v.rejected, "XMP: use the sidecar rating");
        CHECK(v.labels == (1 | 8), "XMP: return darktable color labels as bits");
        CHECK(v.edited.toBool(), "XMP: mark edited when the hash differs from auto and basic");
        CHECK(v.keywords == QStringList{QStringLiteral("travel|japan")},
              "XMP: keep hierarchy and omit internal darktable tags");
        CHECK(v.takenAt.toString() == QLatin1String("2023-02-19 17:52:53"), "XMP: prefer the sidecar capture date");
        CHECK(qFuzzyCompare(v.latitude.toDouble(), -48.5), "XMP: convert southern latitude");
        CHECK(v.title.toString() == QLatin1String("Titre"), "XMP: read title");
        CHECK(v.publisher.toString() == QLatin1String("Studio") &&
              v.notes.toString() == QLatin1String("Notes de la version"), "XMP: read publisher and notes per version");

        const SidecarData autoOnly = parseSidecar(xmp(
            "darktable:xmp_version=\"5\" darktable:history_auto_hash=\"a\" "
            "darktable:history_current_hash=\"a\" xmp:Rating=\"-1\"", ""));
        const LibraryVersion av = mergeVersion(0, QStringLiteral("/x.xmp"), &autoOnly, exifBase);
        CHECK(av.edited.isValid() && !av.edited.toBool(), "XMP: automatic settings alone do not count as edited");
        CHECK(av.rejected && av.rating == 0, "XMP: rating -1 marks rejection");
        CHECK(av.keywords.isEmpty(), "XMP: trust a darktable sidecar with no keywords");

        exifBase.raw[QStringLiteral("Notes")] = QStringLiteral("Embedded");
        const SidecarData oldNotes = parseSidecar(xmp("darktable:notes=\"Old Immage\"", ""));
        const SidecarData bothNotes = parseSidecar(xmp(
            "darktable:notes=\"Old Immage\" acdsee:notes=\"Current\"", ""));
        const SidecarData clearedNotes = parseSidecar(xmp(
            "darktable:notes=\"Old Immage\"", "<acdsee:notes/>"));
        CHECK(mergeVersion(0, QStringLiteral("/x.xmp"), &oldNotes, exifBase).notes.toString()
                  == QLatin1String("Old Immage")
              && mergeVersion(0, QStringLiteral("/x.xmp"), &bothNotes, exifBase).notes.toString()
                  == QLatin1String("Current")
              && mergeVersion(0, QStringLiteral("/x.xmp"), &clearedNotes, exifBase).notes.isNull()
              && mergeVersion(0, QStringLiteral("/x.xmp"), &autoOnly, exifBase).notes.isNull()
              && mergeVersion(0, QString(), nullptr, exifBase).notes.toString() == QLatin1String("Embedded"),
              "XMP: prefer standard notes and fall back to legacy Immage notes");

        const SidecarData managed = parseSidecar(xmp("immage:locationManaged=\"True\"", ""));
        CHECK(mergeVersion(0, QStringLiteral("/x.xmp"), &managed, exifBase).latitude.isNull(),
              "XMP: locationManaged indicates deliberate GPS removal");
        const SidecarData foreign = parseSidecar(xmp("xmp:Label=\"Green\"", ""));
        const LibraryVersion fv = mergeVersion(0, QStringLiteral("/x.xmp"), &foreign, exifBase);
        CHECK(fv.labels == 4 && !fv.edited.isValid(), "XMP: read another application's label and leave edit state unknown");
        CHECK(fv.keywords == QStringList{QStringLiteral("embedded")}, "XMP: fall back to embedded keywords");
        CHECK(!parseSidecar("<x:xmpmeta><broken").ok, "XMP: flag an invalid sidecar");

        const LibraryFileLabels labels = fileLabels(QStringLiteral("a.jpeg"), exifBase);
        CHECK(labels.kind == QLatin1String("JPEG") && labels.extension == QLatin1String("JPG"),
              "XMP: file type matches the client");
        CHECK(fileLabels(QStringLiteral("a.ORF"), exifBase).kind == QLatin1String("RAW"), "XMP: classify the RAW group");

        // Exercise the full on-disk cycle.
        const QString lib = baseDir + QStringLiteral("/library");
        QDir().mkpath(lib + QStringLiteral("/2024/sub"));
        auto put = [](const QString& path, const QByteArray& bytes) {
            QFile f(path);
            if (f.open(QIODevice::WriteOnly)) f.write(bytes);
        };
        writeBytes(lib + QStringLiteral("/2024/a.nef"), 100);
        writeBytes(lib + QStringLiteral("/2024/a_01.nef"), 110);       // Real file with a version-like name
        QImage source(640, 480, QImage::Format_RGB32);
        source.fill(Qt::blue);
        CHECK(source.save(lib + QStringLiteral("/2024/b.jpg"), "JPEG"), "Library: generate the test JPEG");
        writeBytes(lib + QStringLiteral("/2024/sub/c.sr2"), 130);      // Additional format
        put(lib + QStringLiteral("/2024/a.nef.xmp"), edited);
        put(lib + QStringLiteral("/2024/a_02.nef.xmp"), xmp(
            "xmp:Rating=\"2\" darktable:xmp_version=\"5\"",
            "<dc:subject><rdf:Bag><rdf:li>copy-only</rdf:li></rdf:Bag></dc:subject>"));
        put(lib + QStringLiteral("/2024/a_01.nef.xmp"), xmp("xmp:Rating=\"5\"", ""));
        put(lib + QStringLiteral("/2024/b.xmp"), xmp("xmp:Rating=\"3\"", ""));

        PhotoRepository lrepo(QStringLiteral("smoke:library"));
        CHECK(lrepo.open(lib + QStringLiteral("/db.sqlite")), "Library: open database and migrate schema v7");
        const int libFolder = lrepo.addFolder(lib, lib, QVariant(), true, false, QVariant(), nowIso());

        Indexer plain(&lrepo, nullptr, {lib});
        plain.run(IndexMode::Full, {}, QStringLiteral("cli"));
        CHECK(lrepo.summary().value(QStringLiteral("files_present")).toInt() == 3,
              "Library disabled: skip additional formats");
        CHECK(lrepo.libraryList({}, 1, 50).value(QStringLiteral("total")).toInt() == 0,
              "Library disabled: skip XMP data");

        Indexer lidx(&lrepo, nullptr, {lib});
        lidx.setLibraryEnabled(true);
        lidx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
        const QJsonArray libraryTree = lrepo.librarySubfolders(lib).value("items").toArray();
        CHECK(libraryTree.size() == 1 &&
              libraryTree.first().toObject().value("path").toString() == lib + "/2024" &&
              libraryTree.first().toObject().value("has_children").toBool(),
              "library subfolders: immediate child with deeper descendants");
        const QJsonArray yearTree = lrepo.librarySubfolders(lib + "/2024").value("items").toArray();
        CHECK(yearTree.size() == 1 &&
              yearTree.first().toObject().value("path").toString() == lib + "/2024/sub" &&
              !yearTree.first().toObject().value("has_children").toBool(),
              "library subfolders: leaf and direct photos excluded");
        CHECK(lrepo.librarySubfolders(lib + "/202").value("items").toArray().isEmpty(),
              "library subfolders: reject sibling paths with similar prefixes");
        CHECK(lrepo.libraryList({}, 1, 50).value(QStringLiteral("total")).toInt() == 4,
              "Library: reread existing photos and include the new format");

        auto total = [&lrepo](const LibraryFilter& f) {
            return lrepo.libraryList(f, 1, 50).value(QStringLiteral("total")).toInt();
        };
        LibraryFilter parent; parent.keywords = {QStringLiteral("travel")};
        CHECK(total(parent) == 1, "Filter: parent keyword includes descendant keywords");
        LibraryFilter partial; partial.keywords = {QStringLiteral("trav")};
        CHECK(total(partial) == 0, "Filter: a partial keyword does not match as a parent");
        LibraryFilter sameVersion; sameVersion.keywords = {QStringLiteral("copy-only")}; sameVersion.minRating = 4;
        CHECK(total(sameVersion) == 0, "Filter: every condition applies to the same version");
        LibraryFilter copyOnly; copyOnly.keywords = {QStringLiteral("copy-only")}; copyOnly.minRating = 2;
        const QJsonObject copyPage = lrepo.libraryList(copyOnly, 1, 50);
        const QJsonObject item = copyPage.value(QStringLiteral("items")).toArray().at(0).toObject();
        CHECK(item.value(QStringLiteral("matched_versions")).toArray() == QJsonArray{2},
              "Filter: report the matched version");
        CHECK(item.value(QStringLiteral("versions")).toArray().size() == 2, "Versions: include nested copies");
        CHECK(item.value(QStringLiteral("relative_path")).toString() == QLatin1String("2024/a.nef"),
              "Versions: path is relative to the root");
        LibraryFilter editedOnly; editedOnly.edited = QStringLiteral("edited");
        CHECK(total(editedOnly) == 1, "Filter: edited photos");
        LibraryFilter uneditedOnly; uneditedOnly.edited = QStringLiteral("unedited");
        CHECK(total(uneditedOnly) == 1, "Filter: no sidecar is unedited and unknown state is excluded");
        LibraryFilter realFile; realFile.filename = QStringLiteral("a_01"); realFile.minRating = 5;
        CHECK(total(realFile) == 1, "Sidecar: a real a_01 file retains its own sidecar");
        LibraryFilter shared; shared.filename = QStringLiteral("b.jpg"); shared.minRating = 3;
        CHECK(total(shared) == 1, "Sidecar: fall back to b.xmp");
        const QJsonObject jpeg = lrepo.libraryList(shared, 1, 50).value(QStringLiteral("items"))
            .toArray().at(0).toObject();
        CHECK(jpeg.value(QStringLiteral("original_width")).toInt() == 640 &&
              jpeg.value(QStringLiteral("original_height")).toInt() == 480 &&
              jpeg.value(QStringLiteral("sensor_width")).toInt() == 640 &&
              jpeg.value(QStringLiteral("sensor_height")).toInt() == 480,
              "Library: read JPEG original and sensor dimensions without an EXIF extractor");

        // Verify ExifExtractor maps exposure_program, metering_mode, and sensor dimensions.
        QString mapErr;
        const ExifData mapped = ExifExtractor::mapTags(QStringLiteral(
            R"([{"SourceFile":"a.raf","ExposureProgram":"Aperture-priority AE","MeteringMode":"Multi-segment","RawImageWidth":4936,"RawImageHeight":3296,"ExifImageWidth":1920,"ExifImageHeight":1280}])"),
            &mapErr);
        CHECK(mapped.ok && mapped.exposureProgram.toString() == QLatin1String("Aperture-priority AE")
              && mapped.meteringMode.toString() == QLatin1String("Multi-segment")
              && ExifExtractor::sensorSize(mapped.raw, true) == QSize(4936, 3296)
              && ExifExtractor::originalSize(mapped.raw, true) == QSize(1920, 1280),
              "ExifExtractor: extract exposure_program, metering_mode, and RAW sensor dimensions");
        {
            ExifData fullExif = mapped;
            fullExif.originalWidth = 1920;
            fullExif.originalHeight = 1280;
            fullExif.sensorWidth = 4936;
            fullExif.sensorHeight = 3296;
            FileInfo rawInfo;
            rawInfo.path = lib + QStringLiteral("/2024/c.raf");
            rawInfo.directory = lib + QStringLiteral("/2024");
            rawInfo.filename = QStringLiteral("c.raf");
            rawInfo.extension = QStringLiteral(".raf");
            rawInfo.fileType = QStringLiteral("raw");
            rawInfo.size = 100;
            rawInfo.mtime = 1700000000;
            const int cId = lrepo.insertFile(libFolder, rawInfo, fullExif, true, QStringLiteral("2026-01-01T00:00:00Z"));
            LibraryFileLabels labels;
            labels.kind = QStringLiteral("RAW");
            labels.extension = QStringLiteral("raf");
            LibraryVersion lv;
            lv.version = 0;
            lrepo.storeLibrary(cId, QStringLiteral("fp-c"), labels, {lv});
            LibraryFilter cFilter; cFilter.filename = QStringLiteral("c.raf");
            const QJsonObject cObj = lrepo.libraryList(cFilter, 1, 10).value(QStringLiteral("items")).toArray().at(0).toObject();
            CHECK(cObj.value(QStringLiteral("exposure_program")).toString() == QLatin1String("Aperture-priority AE")
                  && cObj.value(QStringLiteral("metering_mode")).toString() == QLatin1String("Multi-segment")
                  && cObj.value(QStringLiteral("original_width")).toInt() == 1920
                  && cObj.value(QStringLiteral("original_height")).toInt() == 1280
                  && cObj.value(QStringLiteral("sensor_width")).toInt() == 4936
                  && cObj.value(QStringLiteral("sensor_height")).toInt() == 3296,
                  "Library: round-trip exposure_program, metering_mode, and sensor dimensions");
            lrepo.markMissing({cId}, QStringLiteral("2026-01-01T00:00:00Z"));
        }
        const QJsonArray metadataVersions = item.value(QStringLiteral("versions")).toArray();
        CHECK(metadataVersions.at(0).toObject().value(QStringLiteral("publisher")).toString() == QLatin1String("Studio") &&
              metadataVersions.at(0).toObject().value(QStringLiteral("notes")).toString() == QLatin1String("Notes de la version") &&
              metadataVersions.at(1).toObject().value(QStringLiteral("publisher")).isNull() &&
              metadataVersions.at(1).toObject().value(QStringLiteral("notes")).isNull(),
              "Library: publisher and notes are version-specific");
        LibraryFilter kind; kind.kinds = {QStringLiteral("RAW")};
        CHECK(total(kind) == 3, "Filter: RAW group");
        LibraryFilter folder; folder.folderPath = lib + QStringLiteral("/2024");
        CHECK(total(folder) == 3, "Filter: folder only");
        folder.recursive = true;
        CHECK(total(folder) == 4, "Filter: folder and subfolders");

        const QJsonObject facets = lrepo.libraryFacets({});
        bool parentCounted = false;
        for (const QJsonValue& value : facets.value(QStringLiteral("keywords")).toArray())
            parentCounted = parentCounted || (value.toObject().value(QStringLiteral("value")).toString() == QLatin1String("travel")
                                              && value.toObject().value(QStringLiteral("count")).toInt() == 1);
        CHECK(parentCounted, "Facets: count parent keyword level");

        // Detect a sidecar-only modification without touching the image.
        put(lib + QStringLiteral("/2024/b.xmp"), xmp("xmp:Rating=\"1\" dc:format=\"changed\"", ""));
        lidx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
        LibraryFilter lowered; lowered.filename = QStringLiteral("b.jpg"); lowered.minRating = 2;
        CHECK(total(lowered) == 0, "A modified sidecar updates the rating");

        const QJsonArray allItems = lrepo.libraryList({}, 1, 50).value(QStringLiteral("items")).toArray();
        const int id1 = allItems.at(0).toObject().value(QStringLiteral("id")).toInt();
        const int id2 = allItems.at(1).toObject().value(QStringLiteral("id")).toInt();
        const QJsonArray batchRaw = lrepo.libraryPhotos({id2, id1, 999999}, true);
        CHECK(batchRaw.size() == 2
              && batchRaw.at(0).toObject().value(QStringLiteral("id")).toInt() == id2
              && batchRaw.at(1).toObject().value(QStringLiteral("id")).toInt() == id1,
              "libraryPhotos preserves input order and skips unknown IDs");
        CHECK(batchRaw.at(0).toObject().contains(QStringLiteral("raw_exif"))
              && batchRaw.at(1).toObject().contains(QStringLiteral("raw_exif")),
              "libraryPhotos includes raw_exif with withRaw=true");
        const QJsonArray batchNoRaw = lrepo.libraryPhotos({id2, id1}, false);
        CHECK(batchNoRaw.size() == 2
              && !batchNoRaw.at(0).toObject().contains(QStringLiteral("raw_exif"))
              && !batchNoRaw.at(1).toObject().contains(QStringLiteral("raw_exif")),
              "libraryPhotos omits raw_exif with withRaw=false");

        lrepo.purgeFolder(libFolder);
        CHECK(lrepo.libraryList({}, 1, 50).value(QStringLiteral("total")).toInt() == 0,
              "Purge removes a file's XMP data");
        lrepo.close();
    }

    {
        const QString root = base + QStringLiteral("/videos");
        QDir().mkpath(root);
        const QStringList extensions = {".MOV", ".mp4", ".m4v", ".mts", ".m2ts", ".avi", ".webm", ".mkv"};
        const QString videoPath = root + QStringLiteral("/clip.MOV");
        const QString sidecarPath = videoPath + QStringLiteral(".xmp");
        for (const QString& ext : extensions)
            writeBytes(root + QStringLiteral("/clip") + ext, 100);
        writeBytes(root + QStringLiteral("/clip.jpg"), 200);
        auto writeSidecar = [](const QString& path, int rating, const QByteArray& keyword) {
            const QByteArray data = QByteArrayLiteral(
                "<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\" "
                "xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\" "
                "xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
                "<rdf:Description xmp:Rating=\"")
                + QByteArray::number(rating) + "\"><dc:subject><rdf:Bag><rdf:li>" + keyword
                + "</rdf:li></rdf:Bag></dc:subject></rdf:Description></rdf:RDF>";
            QFile f(path);
            return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
        };
        CHECK(writeSidecar(sidecarPath, 3, "original"), "video: write qualified XMP");
        CHECK(writeSidecar(root + QStringLiteral("/clip_01.MOV.xmp"), 5, "copy"),
              "video: write virtual-copy-shaped XMP");
        CHECK(scanFolder(root, true).files.size() == 1, "video: image-only scan excludes videos");
        CHECK(scanFolder(root, true, {}, true).files.size() == 9, "video: library scan includes all formats");

        PhotoRepository repo(QStringLiteral("smoke:video"));
        CHECK(repo.open(root + QStringLiteral("/db.sqlite")), "video: open catalog");
        repo.addFolder(root, root, QVariant(), true, false, QVariant(), nowIso());
        Indexer indexer(&repo, nullptr, {root});
        indexer.setLibraryEnabled(true);
        indexer.run(IndexMode::Full, {}, QStringLiteral("cli"));

        LibraryFilter videos;
        videos.kinds = {QStringLiteral("VIDEO")};
        CHECK(repo.libraryList(videos, 1, 50).value(QStringLiteral("total")).toInt() == 8,
              "video: VIDEO kind selects all eight videos");
        LibraryFilter mov = videos;
        mov.kinds = {QStringLiteral("MOV")};
        mov.keywords = {QStringLiteral("original")};
        const QJsonArray items = repo.libraryList(mov, 1, 50).value(QStringLiteral("items")).toArray();
        const QJsonObject clip = items.at(0).toObject();
        const QJsonArray versions = clip.value(QStringLiteral("versions")).toArray();
        CHECK(items.size() == 1 && clip.value(QStringLiteral("file_type")) == QLatin1String("video")
              && clip.value(QStringLiteral("kind")) == QLatin1String("VIDEO")
              && clip.value(QStringLiteral("extension")) == QLatin1String(".mov")
              && clip.value(QStringLiteral("file_ext")) == QLatin1String("MOV"),
              "video: extension and XMP keyword filter return the video wire fields");
        CHECK(versions.size() == 1
              && versions.at(0).toObject().value(QStringLiteral("rating")).toInt() == 3,
              "video: qualified XMP sets rating without creating a virtual copy");

        auto videoFacet = [&repo](const LibraryFilter& filter) {
            for (const QJsonValue& value : repo.libraryFacets(filter).value(QStringLiteral("kinds")).toArray()) {
                const QJsonObject entry = value.toObject();
                if (entry.value(QStringLiteral("value")) == QLatin1String("VIDEO"))
                    return entry.value(QStringLiteral("count")).toInt();
            }
            return 0;
        };
        CHECK(videoFacet({}) == 8 && videoFacet(videos) == 8,
              "video: both facet query paths count the VIDEO group");
        CHECK(repo.thumbnailCandidates(0, 20).size() == 1,
              "video: photo thumbnail warmer only receives the photo");

        qint64 cursor = feedHighWater(repo);
        CHECK(writeSidecar(sidecarPath, 4, "updated-keyword"), "video: update qualified XMP");
        indexer.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
        const auto delta = repo.libraryChanges(cursor, kAfterAll, 50).value(QStringLiteral("items")).toArray();
        const QJsonObject changed = delta.at(0).toObject();
        CHECK(delta.size() == 1 && changed.value(QStringLiteral("id")) == clip.value(QStringLiteral("id"))
              && changed.value(QStringLiteral("file_type")) == QLatin1String("video")
              && changed.value(QStringLiteral("versions")).toArray().at(0).toObject()
                     .value(QStringLiteral("rating")).toInt() == 4,
              "video: XMP-only update publishes a complete video through the change feed");

        cursor = feedHighWater(repo);
        CHECK(QFile::remove(videoPath), "video: remove video fixture");
        indexer.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
        const auto missing = repo.libraryChanges(cursor, kAfterAll, 50).value(QStringLiteral("items")).toArray();
        CHECK(missing.size() == 1 && missing.at(0).toObject().value(QStringLiteral("state")) == QLatin1String("missing"),
              "video: removed video publishes a missing row");
        const QJsonObject mediaCounts = repo.catalogCounts();
        CHECK(mediaCounts.value(QStringLiteral("photos_present")).toInt(-1) == 1
              && mediaCounts.value(QStringLiteral("videos_present")).toInt(-1) == 7,
              "video: catalog counts separate present photos and videos");
        repo.close();
    }

    // Change feed in migration 11 covers persistent sequencing, tombstones, and cursors.
    {
        const QString cf = base + QStringLiteral("/changefeed");
        QDir().mkpath(cf + QStringLiteral("/2024"));
        QFile::remove(cf + QStringLiteral("/db.sqlite"));
        auto put = [](const QString& path, const QByteArray& bytes) {
            QFile f(path);
            if (f.open(QIODevice::WriteOnly)) f.write(bytes);
        };
        auto xmpWith = [](int rating, const QByteArray& keyword) {
            return QByteArray("<x:xmpmeta xmlns:x=\"adobe:ns:meta/\" "
                              "xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\" "
                              "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
                              "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
                              "<rdf:RDF><rdf:Description rdf:about=\"\" xmp:Rating=\"")
                + QByteArray::number(rating) + "\"><dc:subject><rdf:Bag><rdf:li>" + keyword
                + "</rdf:li></rdf:Bag></dc:subject></rdf:Description></rdf:RDF></x:xmpmeta>";
        };
        for (int i = 1; i <= 7; ++i)
            writeBytes(cf + QStringLiteral("/2024/p%1.jpg").arg(i), 100 + i);
        put(cf + QStringLiteral("/2024/p1.jpg.xmp"), xmpWith(3, "alpha"));

        PhotoRepository cr(QStringLiteral("smoke:changes"));
        CHECK(cr.open(cf + QStringLiteral("/db.sqlite")), "Changes: open database and apply migration 11");
        const int cfFolder = cr.addFolder(cf, cf, QVariant(), true, false, QVariant(), nowIso());
        Indexer cidx(&cr, nullptr, {cf});
        cidx.setLibraryEnabled(true);
        cidx.run(IndexMode::Full, {}, QStringLiteral("cli"));

        QString catalogId;
        qint64 hw0 = 0;
        CHECK(cr.changeState(&catalogId, &hw0) && hw0 >= 7, "Changes: high_water exceeds the seven indexed files");
        CHECK(QRegularExpression(QStringLiteral("^[0-9a-f]{16}$")).match(catalogId).hasMatch(),
              "Changes: catalog_id is 16 hexadecimal digits");
        QMap<qint64, FeedEntry> mirror = drainFeed(cr, 0, 0, 500);
        CHECK(mirror.size() == 7, "Changes: first read yields seven files");
        bool allPresent = true;
        for (const FeedEntry& e : mirror) allPresent = allPresent && e.state == QLatin1String("present");
        CHECK(allPresent, "Changes: every file is present");
        const QJsonObject firstPage = cr.libraryChanges(0, 0, 500);
        const QJsonObject firstItem = firstPage.value(QStringLiteral("items")).toArray().at(0).toObject();
        CHECK(firstItem.contains(QStringLiteral("versions")) && firstItem.contains(QStringLiteral("relative_path"))
              && firstItem.contains(QStringLiteral("camera")) && firstItem.contains(QStringLiteral("seq")),
              "Changes: present rows include /library fields and versions");
        CHECK(firstPage.value(QStringLiteral("next")).isNull()
              && firstPage.value(QStringLiteral("high_water")).toInteger() == hw0,
              "Changes: final next is null and high_water matches the counter");

        // An unchanged pass assigns no sequences.
        const QMap<qint64, FeedEntry> before = mirror;
        cidx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
        cidx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
        CHECK(feedHighWater(cr) == hw0, "Changes: unchanged passes preserve high_water");
        bool same = true;
        const QMap<qint64, FeedEntry> again = drainFeed(cr, 0, 0, 500);
        for (auto it = before.begin(); it != before.end(); ++it)
            same = same && again.value(it.key()).seq == it->seq;
        CHECK(same && drainFeed(cr, hw0, kAfterAll, 500).isEmpty(),
              "Changes: unchanged passes assign no sequence or feed entry");

        // A sidecar-only change updates the file and its versions.
        put(cf + QStringLiteral("/2024/p1.jpg.xmp"), xmpWith(5, "beta"));
        cidx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
        QJsonObject lastPage;
        const QMap<qint64, FeedEntry> side = drainFeed(cr, hw0, kAfterAll, 500, {}, nullptr, nullptr, &lastPage);
        CHECK(side.size() == 1 && side.begin()->state == QLatin1String("present") && feedHighWater(cr) > hw0,
              "Changes: modified sidecar assigns a sequence to one file");
        const QJsonObject sideItem = cr.libraryChanges(hw0, kAfterAll, 500).value(QStringLiteral("items")).toArray().at(0).toObject();
        CHECK(sideItem.value(QStringLiteral("versions")).toArray().at(0).toObject()
                  .value(QStringLiteral("rating")).toInt() == 5,
              "Changes: include the complete current list of versions");
        qint64 hw1 = feedHighWater(cr);

        // Remove a file and then restore it.
        const QString gone = cf + QStringLiteral("/2024/p7.jpg");
        QFile::remove(gone);
        cidx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
        const QMap<qint64, FeedEntry> miss = drainFeed(cr, hw1, kAfterAll, 500);
        CHECK(miss.size() == 1 && miss.begin()->state == QLatin1String("missing")
                  && miss.begin()->path == gone,
              "Changes: a disappeared file yields a missing entry");
        cidx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
        CHECK(drainFeed(cr, feedHighWater(cr), kAfterAll, 500).isEmpty() && feedHighWater(cr) == hw1 + 1,
              "Changes: no new entries after an unchanged pass");
        hw1 = feedHighWater(cr);
        writeBytes(gone, 107);   // Same size and mtime to the second allow the touchSeen path.
        cidx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
        const QMap<qint64, FeedEntry> back = drainFeed(cr, hw1, kAfterAll, 500);
        CHECK(back.size() == 1 && back.begin()->state == QLatin1String("present"),
              "Changes: a returning file gets a new sequence and becomes present");
        hw1 = feedHighWater(cr);

        // Soft-deleting a folder assigns one sequence to all its missing files.
        cr.softDeleteFolder(cfFolder, nowIso());
        const qint64 hw2 = feedHighWater(cr);
        int pages = 0;
        bool orderOk = true;
        const QMap<qint64, FeedEntry> soft = drainFeed(cr, hw1, kAfterAll, 3, {}, &pages, &orderOk);
        bool allMissing = soft.size() == 7;
        qint64 sharedSeq = soft.isEmpty() ? -1 : soft.begin()->seq;
        bool oneSeq = true;
        for (const FeedEntry& e : soft) { allMissing = allMissing && e.state == QLatin1String("missing"); oneSeq = oneSeq && e.seq == sharedSeq; }
        CHECK(allMissing && hw2 == hw1 + 1, "Changes: removing a folder marks its seven files missing");
        CHECK(oneSeq && pages == 3 && orderOk,
              "Changes: composite cursor yields all seven rows sharing a sequence once");

        // Paginate during writes through a separate connection.
        cr.restoreFolder(cfFolder);
        cidx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
        QMap<qint64, FeedEntry> live = drainFeed(cr, 0, 0, 500);
        CHECK(live.size() == 7, "Changes: restoring the folder returns seven files");
        const qint64 hwStart = feedHighWater(cr);
        PhotoRepository other(QStringLiteral("smoke:changes-writer"));
        CHECK(other.open(cf + QStringLiteral("/db.sqlite")), "Changes: open a second write connection");
        Indexer otherIdx(&other, nullptr, {cf});
        otherIdx.setLibraryEnabled(true);
        QMap<qint64, FeedEntry> mirror2;
        {
            qint64 seq = 0, id = 0;
            int step = 0;
            for (int guard = 0; guard < 100; ++guard) {
                const QJsonObject page = cr.libraryChanges(seq, id, 2);
                for (const QJsonValue& v : page.value(QStringLiteral("items")).toArray()) {
                    const QJsonObject o = v.toObject();
                    mirror2[o.value(QStringLiteral("id")).toInteger()] =
                        {o.value(QStringLiteral("seq")).toInteger(), o.value(QStringLiteral("state")).toString(), {}};
                }
                if (step == 0) {
                    other.markMissing({static_cast<int>(live.firstKey())}, nowIso());
                } else if (step == 1) {
                    put(cf + QStringLiteral("/2024/p8.jpg"), QByteArray(108, 'x'));
                    otherIdx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));
                }
                ++step;
                const QJsonValue next = page.value(QStringLiteral("next"));
                if (!next.isObject())
                    break;
                seq = next.toObject().value(QStringLiteral("seq")).toInteger();
                id = next.toObject().value(QStringLiteral("id")).toInteger();
            }
            // Catch up from the previous high-water mark and compare with a fresh read.
            const QJsonObject tail = cr.libraryChanges(seq, id, 500);
            for (const QJsonValue& v : tail.value(QStringLiteral("items")).toArray()) {
                const QJsonObject o = v.toObject();
                mirror2[o.value(QStringLiteral("id")).toInteger()] =
                    {o.value(QStringLiteral("seq")).toInteger(), o.value(QStringLiteral("state")).toString(), {}};
            }
            const QMap<qint64, FeedEntry> fresh = drainFeed(cr, 0, 0, 500);
            bool equal = fresh.size() == mirror2.size() && fresh.size() == 8;
            for (auto it = fresh.begin(); equal && it != fresh.end(); ++it)
                equal = mirror2.value(it.key()).state == it->state && mirror2.value(it.key()).seq == it->seq;
            CHECK(equal && feedHighWater(cr) > hwStart,
                  "Changes: paginating during writes produces the same mirror as a fresh read");
        }
        other.close();

        // Purge a file to create a tombstone, then recreate its ID.
        QMap<qint64, FeedEntry> beforePurge = drainFeed(cr, 0, 0, 500);
        const qint64 hwBeforePurge = feedHighWater(cr);
        CHECK(cr.purgeFolder(cfFolder) == 8, "Changes: purging a folder removes eight files");
        const QMap<qint64, FeedEntry> tombs = drainFeed(cr, hwBeforePurge, kAfterAll, 500);
        bool tombsOk = tombs.size() == 8;
        for (auto it = tombs.begin(); tombsOk && it != tombs.end(); ++it)
            tombsOk = it->state == QLatin1String("deleted") && !it->path.isEmpty()
                      && beforePurge.contains(it.key()) && it->seq > hwBeforePurge;
        CHECK(tombsOk, "Changes: purge yields eight deleted entries");
        CHECK(cr.libraryChanges(0, 0, 500).value(QStringLiteral("items")).toArray().size() == 8,
              "Changes: only tombstones remain after purge");
        const int cfFolder2 = cr.addFolder(cf, cf, QVariant(), true, false, QVariant(), nowIso());
        Q_UNUSED(cfFolder2);
        Indexer reidx(&cr, nullptr, {cf});
        reidx.setLibraryEnabled(true);
        reidx.run(IndexMode::Full, {}, QStringLiteral("cli"));
        const QMap<qint64, FeedEntry> reborn = drainFeed(cr, 0, 0, 500);
        int deletedLeft = 0, presentNow = 0;
        QSet<qint64> presentIds;
        for (auto it = reborn.begin(); it != reborn.end(); ++it) {
            if (it->state == QLatin1String("deleted")) ++deletedLeft;
            if (it->state == QLatin1String("present")) { ++presentNow; presentIds.insert(it.key()); }
        }
        bool noGhost = true;
        for (auto it = reborn.begin(); it != reborn.end(); ++it)
            if (it->state == QLatin1String("deleted") && presentIds.contains(it.key())) noGhost = false;
        CHECK(presentNow == 8 && noGhost && deletedLeft == 0,
              "Changes: recreating an ID removes its tombstone");

        // A held write lock rejects the sequenced write without autocommit
        // fallback. Retry after releasing the lock.
        {
            const qint64 victim = presentIds.values().first();
            QString idLock;
            qint64 hwLock = 0;
            cr.changeState(&idLock, &hwLock);
            const QMap<qint64, FeedEntry> beforeLock = drainFeed(cr, 0, 0, 500);
            QSqlDatabase mine = QSqlDatabase::database(QStringLiteral("smoke:changes"));
            QSqlQuery(mine).exec(QStringLiteral("PRAGMA busy_timeout = 50"));
            {
                QSqlDatabase locker = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                                QStringLiteral("smoke:locker"));
                locker.setDatabaseName(cf + QStringLiteral("/db.sqlite"));
                const bool opened = locker.open();
                QSqlQuery lq(locker);
                const bool locked = opened && lq.exec(QStringLiteral("BEGIN IMMEDIATE"));
                CHECK(locked, "Changes: take a write lock on a second connection");
                const int idBusy = cr.insertFile(0, FileInfo(), ExifData(), false, nowIso());
                cr.markMissing({static_cast<int>(victim)}, nowIso());
                QString idDuring;
                qint64 hwDuring = 0;
                cr.changeState(&idDuring, &hwDuring);
                const QMap<qint64, FeedEntry> during = drainFeed(cr, 0, 0, 500);
                bool same = during.size() == beforeLock.size();
                for (auto it = beforeLock.begin(); same && it != beforeLock.end(); ++it)
                    same = during.contains(it.key()) && during.value(it.key()).seq == it->seq
                           && during.value(it.key()).state == it->state;
                CHECK(idBusy == -1 && hwDuring == hwLock && same,
                      "Changes: a locked database rejects writes and preserves sequence and rows");
                lq.exec(QStringLiteral("ROLLBACK"));
                locker.close();
            }
            QSqlDatabase::removeDatabase(QStringLiteral("smoke:locker"));
            cr.markMissing({static_cast<int>(victim)}, nowIso());
            QString idAfterLock;
            qint64 hwAfterLock = 0;
            cr.changeState(&idAfterLock, &hwAfterLock);
            const QMap<qint64, FeedEntry> afterLock = drainFeed(cr, 0, 0, 500);
            CHECK(hwAfterLock > hwLock && afterLock.value(victim).state == QLatin1String("missing"),
                  "Changes: releasing the lock allows a write and assigns a sequence");
            QSqlQuery(mine).exec(QStringLiteral("PRAGMA busy_timeout = 5000"));
        }

        // ETag and high_water never go backward. Reset rotates catalog_id.
        QString idBefore;
        qint64 hwBeforeReset = 0;
        cr.changeState(&idBefore, &hwBeforeReset);
        cr.purgeAll();
        QString idAfter;
        qint64 hwAfterReset = 0;
        cr.changeState(&idAfter, &hwAfterReset);
        CHECK(idAfter != idBefore && QRegularExpression(QStringLiteral("^[0-9a-f]{16}$")).match(idAfter).hasMatch(),
              "Changes: purgeAll rotates catalog_id");
        CHECK(hwAfterReset >= hwBeforeReset && cr.libraryChanges(0, 0, 500).value(QStringLiteral("items")).toArray().isEmpty(),
              "Changes: purgeAll preserves a monotonic counter and empties the feed");
        cr.close();
    }

    // Migrations 11 and 12 initialize the feed and republish existing rows.
    {
        const QString v10 = base + QStringLiteral("/v10.sqlite");
        {
            QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("smoke:v10"));
            raw.setDatabaseName(v10);
            bool okRaw = raw.open();
            for (int v = 1; okRaw && v <= 10; ++v)
                for (const QString& st : migrationStatements(v)) {
                    QSqlQuery q(raw);
                    okRaw = q.exec(st) && okRaw;
                }
            QSqlQuery q(raw);
            okRaw = q.exec(QStringLiteral("PRAGMA user_version = 10")) && okRaw;
            okRaw = q.exec(QStringLiteral("INSERT INTO folders (id, path, root_path, added_at) VALUES (1, '/p', '/p', 'x')")) && okRaw;
            for (int id : {5, 9, 12})
                okRaw = QSqlQuery(raw).exec(QStringLiteral(
                    "INSERT INTO files (id, folder_id, path, directory, filename, size, mtime, first_seen_at, "
                    "last_seen_at, last_indexed_at) VALUES (%1, 1, '/p/%1.jpg', '/p', '%1.jpg', 1, 1, 'x', 'x', 'x')")
                    .arg(id)) && okRaw;
            for (int id : {5, 9, 12})   // The feed requires library details for each present file.
                okRaw = QSqlQuery(raw).exec(QStringLiteral(
                    "INSERT INTO library_files VALUES (%1, '', 'JPEG', 'jpg', '', '', '', '', '', '', '')")
                    .arg(id)) && okRaw;
            CHECK(okRaw, "Migration 11: create a v10 database");
            raw.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("smoke:v10"));
        PhotoRepository mig(QStringLiteral("smoke:v10repo"));
        CHECK(mig.open(v10), "Migration 11: migrate a v10 database");
        const QMap<qint64, FeedEntry> m = drainFeed(mig, 12, kAfterAll, 1);
        const qint64 hw = feedHighWater(mig);
        CHECK(m.size() == 3 && hw == 14 && m.value(5).seq == hw && m.value(9).seq == hw && m.value(12).seq == hw,
              "Migration 13: republish existing rows with the same sequence");
        const QJsonObject migrated = mig.libraryChanges(12, kAfterAll, 1)
            .value(QStringLiteral("items")).toArray().at(0).toObject();
        CHECK(migrated.value(QStringLiteral("first_seen_at")).toString() == QLatin1String("x")
              && migrated.value(QStringLiteral("original_width")).isNull()
              && migrated.value(QStringLiteral("original_height")).isNull()
              && migrated.value(QStringLiteral("exposure_program")).isNull()
              && migrated.value(QStringLiteral("metering_mode")).isNull()
              && migrated.value(QStringLiteral("sensor_width")).isNull()
              && migrated.value(QStringLiteral("sensor_height")).isNull(),
              "Migration 13: retain first-indexed date and leave new EXIF fields unknown until scan");
        mig.close();
    }

    // Reject cross-origin writes when Origin differs from Host.
    CHECK(!isCrossOriginWrite("POST", "", "pi:8791"), "Requests without Origin are allowed");
    CHECK(!isCrossOriginWrite("POST", "http://pi:8791", "pi:8791"), "Same-origin requests are allowed");
    CHECK(isCrossOriginWrite("POST", "http://evil.example", "pi:8791"), "Cross-origin requests are rejected");
    CHECK(isCrossOriginWrite("DELETE", "null", "pi:8791"), "Null Origin is rejected");
    CHECK(!isCrossOriginWrite("GET", "http://evil.example", "pi:8791"), "GET is always allowed");

    // If configured, require the API key on /api/.
    CHECK(isAuthorized("", ""), "API key: all requests pass when no key is configured");
    CHECK(isAuthorized("Bearer s3cret", "s3cret"), "API key: correct key is accepted");
    CHECK(isAuthorized("bearer   s3cret ", "s3cret"), "API key: scheme is case-insensitive");
    CHECK(!isAuthorized("", "s3cret"), "API key: missing header is refused");
    CHECK(!isAuthorized("Bearer faux", "s3cret"), "API key: incorrect key is refused");
    CHECK(!isAuthorized("Bearer s3cret2", "s3cret"), "API key: longer key is refused");
    CHECK(!isAuthorized("Basic s3cret", "s3cret"), "API key: a different scheme is refused");
    CHECK(!isAuthorized("Bearer ", "s3cret"), "API key: an empty value is refused");
    CHECK(isApiPath("/api/v1/photos"), "API key: /api/ requires authentication");
    CHECK(!isApiPath("/healthz") && !isApiPath("/status"), "API key: monitoring endpoints remain accessible");

    repo2.close();
    {
        const QString jpegPath = base + QStringLiteral("/plain.JPG");
        QImage original(800, 600, QImage::Format_RGB32);
        original.fill(Qt::blue);
        CHECK(original.save(jpegPath, "JPEG"), "thumbnail: write fixture without an embedded preview");
        PhotoModule photos(QStringLiteral("smoke:thumbnails"), QJsonObject{{"roots", QJsonArray{base}}});
        const QImage thumbnail = QImage::fromData(photos.thumbnailReader(false)(jpegPath), "JPEG");
        CHECK(thumbnail.size() == QSize(400, 300),
              "thumbnail: scale the original JPEG without ExifTool and preserve its aspect ratio");

        QFile originalJpeg(jpegPath);
        CHECK(originalJpeg.open(QIODevice::ReadOnly), "thumbnail: open JPEG for RAW fixture");
        const QByteArray embedded = originalJpeg.readAll();
        originalJpeg.close();
        constexpr int previewIfd = 128 * 1024;
        constexpr int previewOffset = 512 * 1024;
        QByteArray raw(previewIfd + 30, '\0');
        raw.replace(0, 2, "MM");
        const auto put16 = [&](int offset, quint16 value) {
            qToBigEndian(value, raw.data() + offset);
        };
        const auto put32 = [&](int offset, quint32 value) {
            qToBigEndian(value, raw.data() + offset);
        };
        const auto entry = [&](int offset, quint16 tag, quint16 type, quint32 value) {
            put16(offset, tag);
            put16(offset + 2, type);
            put32(offset + 4, 1);
            if (type == 3)
                put16(offset + 8, quint16(value));
            else
                put32(offset + 8, value);
        };
        put16(2, 42);
        put32(4, 8);
        put16(8, 2);
        entry(10, 274, 3, 6); // Rotate 90 degrees.
        entry(22, 330, 4, previewIfd);
        put16(previewIfd, 2);
        entry(previewIfd + 2, 513, 4, previewOffset);
        entry(previewIfd + 14, 514, 4, quint32(embedded.size()));
        QFile rawFile(base + QStringLiteral("/embedded.nef"));
        CHECK(rawFile.open(QIODevice::WriteOnly) && rawFile.write(raw) == raw.size()
              && rawFile.seek(previewOffset) && rawFile.write(embedded) == embedded.size(),
              "thumbnail: write RAW fixture with an out-of-prefix directory and JPEG");
        rawFile.close();
        const auto readThumbnail = photos.thumbnailReader(false);
        const QImage rawThumbnail = QImage::fromData(readThumbnail(rawFile.fileName()), "JPEG");
        CHECK(rawThumbnail.size() == QSize(300, 400),
              "thumbnail: seek to the RAW JPEG, scale it and apply IFD0 orientation without ExifTool");
        CHECK(rawFile.resize(previewOffset + 2), "thumbnail: truncate RAW preview");
        CHECK(readThumbnail(rawFile.fileName()).isEmpty(), "thumbnail: reject a truncated RAW preview");

        // Plain raster stills have no embedded preview, so their pixels are decoded.
        const auto brightness = [](const QImage& image) {
            return qGray(image.convertToFormat(QImage::Format_RGB32).pixel(image.width() / 2, image.height() / 2));
        };
        QImage alpha(600, 300, QImage::Format_ARGB32);
        alpha.fill(Qt::transparent);
        const QString pngPath = base + QStringLiteral("/alpha.png");
        CHECK(alpha.save(pngPath, "PNG"), "thumbnail: write PNG fixture");
        const QImage pngThumbnail = QImage::fromData(readThumbnail(pngPath), "JPEG");
        CHECK(pngThumbnail.size() == QSize(400, 200) && brightness(pngThumbnail) > 240,
              "thumbnail: decode a PNG and flatten transparency on white");
        const QString bmpPath = base + QStringLiteral("/plain.bmp");
        CHECK(original.save(bmpPath, "BMP"), "thumbnail: write BMP fixture");
        CHECK(QImage::fromData(readThumbnail(bmpPath), "JPEG").size() == QSize(400, 300),
              "thumbnail: decode a BMP");
        CHECK(readThumbnail(base + QStringLiteral("/alpha.png")) == readThumbnail(pngPath),
              "thumbnail: a raster thumbnail is stable across reads");

        if (!QImageWriter::supportedImageFormats().contains("tiff")) {
            std::printf("SKIP thumbnail: the Qt TIFF plugin (qt6-image-formats-plugins) is not installed\n");
        } else {
            QImage deep(1000, 600, QImage::Format_RGBX64);
            deep.fill(QColor::fromRgba64(QRgba64::fromRgba64(0x8000, 0x8000, 0x8000, 0xffff)));
            const QString tiffPath = base + QStringLiteral("/scan.tif");
            QImageWriter tiff(tiffPath, "tiff");
            tiff.setTransformation(QImageIOHandler::TransformationRotate90);
            CHECK(tiff.write(deep), "thumbnail: write a 16-bit TIFF fixture");
            const QImage tiffThumbnail = QImage::fromData(readThumbnail(tiffPath), "JPEG");
            CHECK(tiffThumbnail.size() == QSize(240, 400),
                  "thumbnail: decode a TIFF, scale it and apply its orientation");
            const int gray = brightness(tiffThumbnail);
            CHECK(gray > 120 && gray < 136, "thumbnail: a 16-bit TIFF keeps its brightness");
        }
    }

    // --- 11) Scope merging and targeted indexing (runScopes) ---
    {
        // 11a) mergeScope coalesces overlapping scopes.
        {
            QVector<IndexScope> scopes;
            mergeScope(scopes, {1, QStringLiteral("/a"), false});
            mergeScope(scopes, {1, QStringLiteral("/a"), false});
            CHECK(scopes == (QVector<IndexScope>{{1, QStringLiteral("/a"), false}}),
                  "mergeScope ignores an exact duplicate");

            mergeScope(scopes, {1, QStringLiteral("/a"), true});
            CHECK(scopes == (QVector<IndexScope>{{1, QStringLiteral("/a"), true}}),
                  "mergeScope promotes a scope to recursive");

            mergeScope(scopes, {1, QStringLiteral("/a/b"), false});
            mergeScope(scopes, {1, QStringLiteral("/a/b/c"), true});
            CHECK(scopes == (QVector<IndexScope>{{1, QStringLiteral("/a"), true}}),
                  "mergeScope absorbs new descendants under a recursive ancestor");

            QVector<IndexScope> reverse;
            mergeScope(reverse, {1, QStringLiteral("/a/b"), false});
            mergeScope(reverse, {1, QStringLiteral("/a/b/c"), true});
            mergeScope(reverse, {1, QStringLiteral("/a"), true});
            CHECK(reverse == (QVector<IndexScope>{{1, QStringLiteral("/a"), true}}),
                  "mergeScope absorbs existing descendants under a recursive ancestor");

            mergeScope(reverse, {2, QStringLiteral("/a/b"), false});
            CHECK(reverse.size() == 2
                  && reverse.contains(IndexScope{1, QStringLiteral("/a"), true})
                  && reverse.contains(IndexScope{2, QStringLiteral("/a/b"), false}),
                  "mergeScope keeps distinct folder IDs separate");
        }

        // 11b) Scoped indexing, matching files, contexts, and batches over 500 IDs.
        const QString sroot = QDir::cleanPath(base + QStringLiteral("/scoped"));
        const QString subA = sroot + QStringLiteral("/subA");
        const QString subB = sroot + QStringLiteral("/subB");
        const QString subC = sroot + QStringLiteral("/subC");
        const QString subCNested = subC + QStringLiteral("/nested");
        QDir().mkpath(subA);
        QDir().mkpath(subB);
        QDir().mkpath(subCNested);

        writeBytes(subA + QStringLiteral("/a1.jpg"), 100);
        writeBytes(subA + QStringLiteral("/a2.jpg"), 120);
        writeBytes(subB + QStringLiteral("/b1.jpg"), 100);
        writeBytes(subC + QStringLiteral("/c1.jpg"), 100);
        writeBytes(subCNested + QStringLiteral("/cn1.jpg"), 100);

        auto writeCtx = [](const QString& dir, const QByteArray& json) {
            QFile f(dir + QStringLiteral("/.morfphoto.json"));
            if (f.open(QIODevice::WriteOnly)) {
                f.write(json);
                f.close();
            }
        };
        writeCtx(subA, "{\"schema\":2,\"context\":\"EVENEMENT\",\"subject\":\"PERSONNES\"}");
        writeCtx(subC, "{\"schema\":2,\"context\":\"DECOUVERTE\",\"subject\":\"PAYSAGE\"}");

        PhotoRepository srepo(QStringLiteral("smoke:scoped"));
        CHECK(srepo.open(sroot + QStringLiteral("/db.sqlite")), "Scoped indexing: open database");
        const int folderId = srepo.addFolder(sroot, sroot, QVariant(), true, false, QVariant(), nowIso());
        Indexer sidx(&srepo, nullptr, {sroot});
        sidx.run(IndexMode::Incremental, {}, QStringLiteral("cli"));

        CHECK(srepo.summary().value(QStringLiteral("files_present")).toInt() == 5,
              "Full pass finds five present photos");
        CHECK(srepo.getContext(subA).value(QStringLiteral("status")).toString() == QLatin1String("qualified")
              && srepo.getContext(subC).value(QStringLiteral("status")).toString() == QLatin1String("qualified"),
              "subA and subC have qualified contexts");

        const KnownFiles cFlat = srepo.existingFilesInScope(folderId, subC, false);
        const KnownFiles cRec = srepo.existingFilesInScope(folderId, subC, true);
        const KnownFiles cNest = srepo.existingFilesInScope(folderId, subCNested, false);
        CHECK(cFlat.size() == 1 && cFlat.contains(subC + QStringLiteral("/c1.jpg"))
              && cRec.size() == 2 && cRec.contains(subCNested + QStringLiteral("/cn1.jpg"))
              && cNest.size() == 1 && cNest.contains(subCNested + QStringLiteral("/cn1.jpg")),
              "existingFilesInScope distinguishes recursive, nonrecursive, and subfolder scopes");

        const QString sentinelScanAt = QStringLiteral("2020-01-01T00:00:00Z");
        srepo.setFolderScanned(folderId, sentinelScanAt);

        // Change subA and add a file in out-of-scope subB.
        writeBytes(subA + QStringLiteral("/a3.jpg"), 140);
        writeBytes(subA + QStringLiteral("/a1.jpg"), 250);
        QFile::remove(subA + QStringLiteral("/a2.jpg"));
        writeBytes(subB + QStringLiteral("/b2.jpg"), 110);

        sidx.runScopes(IndexMode::Incremental, {{folderId, subA, false}}, QStringLiteral("inotify"));
        CHECK(lastRunInt(srepo, "files_seen") == 2,
              "runScopes(subA) scans only two files under subA");
        CHECK(srepo.catalogCounts().value(QStringLiteral("photos_present")).toInt(-1) == 5,
              "scoped: catalog count includes photos outside the last scan");
        const KnownFiles afterA = srepo.existingFilesInFolder(folderId);
        CHECK(afterA.value(subA + QStringLiteral("/a3.jpg")).state == QLatin1String("present")
              && afterA.value(subA + QStringLiteral("/a1.jpg")).size == 250
              && afterA.value(subA + QStringLiteral("/a2.jpg")).state == QLatin1String("missing"),
              "Scoped pass adds, modifies, and marks missing files in subA");
        CHECK(!afterA.contains(subB + QStringLiteral("/b2.jpg"))
              && afterA.value(subB + QStringLiteral("/b1.jpg")).state == QLatin1String("present")
              && afterA.value(subC + QStringLiteral("/c1.jpg")).state == QLatin1String("present")
              && afterA.value(subCNested + QStringLiteral("/cn1.jpg")).state == QLatin1String("present"),
              "Scoped pass preserves out-of-scope subB and subC");

        QString recordedScanAt;
        const QJsonArray folderDetails = srepo.listFoldersDetail();
        for (const QJsonValue& val : folderDetails) {
            const QJsonObject obj = val.toObject();
            if (obj.value(QStringLiteral("id")).toInt() == folderId)
                recordedScanAt = obj.value(QStringLiteral("last_scan_at")).toString();
        }
        CHECK(recordedScanAt == sentinelScanAt,
              "Partial pass preserves folders.last_scan_at");

        QFile::remove(subA + QStringLiteral("/.morfphoto.json"));
        sidx.runScopes(IndexMode::Incremental, {{folderId, subA, false}}, QStringLiteral("inotify"));
        CHECK(srepo.getContext(subA).value(QStringLiteral("status")).toString() == QLatin1String("unqualified"),
              "Removing subA/.morfphoto.json makes subA unqualified");

        QDir(subC).removeRecursively();
        sidx.runScopes(IndexMode::Incremental, {{folderId, subC, true}}, QStringLiteral("inotify"));
        const KnownFiles afterC = srepo.existingFilesInFolder(folderId);
        CHECK(afterC.value(subC + QStringLiteral("/c1.jpg")).state == QLatin1String("missing")
              && afterC.value(subCNested + QStringLiteral("/cn1.jpg")).state == QLatin1String("missing"),
              "Recursive deletion of subC marks subC and subC/nested missing");
        CHECK(srepo.getContext(subC).value(QStringLiteral("status")).toString() == QLatin1String("unqualified"),
              "Removed subC context yields an unqualified status");
        CHECK(afterC.value(subA + QStringLiteral("/a1.jpg")).state == QLatin1String("present")
              && afterC.value(subA + QStringLiteral("/a3.jpg")).state == QLatin1String("present")
              && afterC.value(subB + QStringLiteral("/b1.jpg")).state == QLatin1String("present"),
              "subA and subB files remain present");

        // 11c) Batch markMissing and touchSeen with more than 500 IDs.
        const QString batchDir = sroot + QStringLiteral("/batch");
        const int batchFolder = srepo.addFolder(batchDir, sroot, QVariant(), true, false, QVariant(), nowIso());
        QVector<int> batchIds;
        batchIds.reserve(550);
        const ExifData emptyExif;
        const QString ts0 = nowIso();
        for (int i = 0; i < 550; ++i) {
            FileInfo fi;
            fi.path = QStringLiteral("%1/img_%2.jpg").arg(batchDir).arg(i);
            fi.directory = batchDir;
            fi.filename = QStringLiteral("img_%1.jpg").arg(i);
            fi.extension = QStringLiteral(".jpg");
            fi.fileType = QStringLiteral("jpeg");
            fi.size = 100;
            fi.mtime = 1700000000;
            batchIds.push_back(srepo.insertFile(batchFolder, fi, emptyExif, false, ts0));
        }
        srepo.markMissing(batchIds, QStringLiteral("2026-01-01T00:00:00Z"));
        const KnownFiles afterMissing = srepo.existingFilesInFolder(batchFolder);
        int nMissing = 0;
        for (auto it = afterMissing.constBegin(); it != afterMissing.constEnd(); ++it)
            if (it->state == QLatin1String("missing"))
                ++nMissing;
        CHECK(nMissing == 550, "Batch markMissing handles 550 IDs");

        srepo.touchSeen(batchIds, QStringLiteral("2026-01-02T00:00:00Z"));
        const KnownFiles afterTouch = srepo.existingFilesInFolder(batchFolder);
        int nPresent = 0;
        for (auto it = afterTouch.constBegin(); it != afterTouch.constEnd(); ++it)
            if (it->state == QLatin1String("present"))
                ++nPresent;
        CHECK(nPresent == 550, "Batch touchSeen handles 550 IDs");

        // 12) Phase 1 covers schema v8, transactions, out-of-root symlinks,
        // unchanged touchSeen calls, and indexable date filters.
        {
            const QJsonArray batchTx = srepo.listFoldersDetail();
            Q_UNUSED(batchTx);
            CHECK(srepo.beginTransaction(), "beginTransaction opens a transaction");
            CHECK(!srepo.beginTransaction(), "A second beginTransaction returns false");
            FileInfo txFi;
            txFi.path = batchDir + QStringLiteral("/tx_rollback.jpg");
            txFi.directory = batchDir;
            txFi.filename = QStringLiteral("tx_rollback.jpg");
            txFi.extension = QStringLiteral(".jpg");
            txFi.fileType = QStringLiteral("jpeg");
            txFi.size = 42;
            txFi.mtime = 1700000042;
            srepo.insertFile(batchFolder, txFi, emptyExif, false, ts0);
            srepo.rollbackTransaction();
            CHECK(!srepo.existingFilesInFolder(batchFolder).contains(txFi.path),
                  "rollbackTransaction undoes insertFile");

            // An unchanged present file retains last_seen_at.
            const QString untouchedPath = subA + QStringLiteral("/a1.jpg");
            const int untouchedId = srepo.existingFilesInFolder(folderId).value(untouchedPath).id;
            const QString seenBefore = srepo.getPhoto(untouchedId, nullptr).value(QStringLiteral("last_seen_at")).toString();
            sidx.runScopes(IndexMode::Incremental, {{folderId, subA, false}}, QStringLiteral("inotify"));
            const QString seenAfter = srepo.getPhoto(untouchedId, nullptr).value(QStringLiteral("last_seen_at")).toString();
            CHECK(seenBefore == seenAfter,
                  "Unchanged present file retains last_seen_at");

            // A returning missing file becomes present.
            srepo.markMissing({untouchedId}, QStringLiteral("2026-01-01T00:00:00Z"));
            CHECK(srepo.existingFilesInFolder(folderId).value(untouchedPath).state == QLatin1String("missing"),
                  "Disappeared file is marked missing");
            sidx.runScopes(IndexMode::Incremental, {{folderId, subA, false}}, QStringLiteral("inotify"));
            CHECK(srepo.existingFilesInFolder(folderId).value(untouchedPath).state == QLatin1String("present"),
                  "Returning missing file becomes present");

#ifdef Q_OS_UNIX
            // Reject symlinks outside allowed roots even with cached folder checks.
            const QString outsideDir = base + QStringLiteral("/outside_root");
            QDir().mkpath(outsideDir);
            const QString outsideFile = outsideDir + QStringLiteral("/secret.jpg");
            {
                QFile f(outsideFile);
                if (f.open(QIODevice::WriteOnly))
                    f.write("out");
            }
            const QString escapeLink = subA + QStringLiteral("/escape.jpg");
            QFile::link(outsideFile, escapeLink);
            sidx.runScopes(IndexMode::Incremental, {{folderId, subA, false}}, QStringLiteral("inotify"));
            CHECK(!srepo.existingFilesInFolder(folderId).contains(escapeLink),
                  "Indexer rejects a symlink to a path outside the root");
            QFile::remove(escapeLink);
#endif
        }

        srepo.close();

        // 13) Phase 2 covers read-only connections, dataVersion, keep-alive,
        // gzip JSON, m_apiReadPool, and conditional thumbnails.
        {
            // Create a valid JPEG for thumbnail, keep-alive, and gzip checks.
            const QString httpRoot = base + QStringLiteral("/http_root");
            QDir().mkpath(httpRoot);
            const QString jpgPath = httpRoot + QStringLiteral("/sample.jpg");
            QImage img(640, 480, QImage::Format_RGB32);
            img.fill(Qt::darkBlue);
            CHECK(img.save(jpgPath, "JPEG", 85), "Generate test JPEG for HTTP checks");

            const QString httpDb = base + QStringLiteral("/http_test.db");
            QJsonObject modParams;
            modParams[QStringLiteral("db_path")] = httpDb;
            modParams[QStringLiteral("roots")] = QJsonArray{httpRoot};
            modParams[QStringLiteral("xmp")] = QJsonObject{{QStringLiteral("enabled"), true}};
            modParams[QStringLiteral("watch")] = QJsonObject{
                {QStringLiteral("scan_on_startup"), false},
                {QStringLiteral("interval_ms"), 0},
                {QStringLiteral("realtime"), false},
            };

            ModuleRegistry reg;
            auto* mod = new PhotoModule(QStringLiteral("photo-http"), modParams, &reg);
            reg.add(mod);
            reg.startAll();

            // Insert enough files to exceed the 1024-byte gzip threshold.
            QJsonObject addedFolder;
            QString addErr;
            CHECK(mod->addFolder(httpRoot, QVariant(), true, false, QVariant(), &addedFolder, &addErr),
                  "Add a folder through the HTTP module");
            {
                PhotoRepository seedRepo(QStringLiteral("smoke-phase2-seed"));
                seedRepo.open(httpDb);
                const int fid = addedFolder.value(QStringLiteral("id")).toInt();
                seedRepo.beginTransaction();
                for (int i = 0; i < 15; ++i) {
                    FileInfo fi;
                    fi.path = QStringLiteral("%1/item_%2.jpg").arg(httpRoot).arg(i);
                    fi.directory = httpRoot;
                    fi.filename = QStringLiteral("item_%1.jpg").arg(i);
                    fi.extension = QStringLiteral(".jpg");
                    fi.fileType = QStringLiteral("jpeg");
                    fi.size = 1000 + i;
                    fi.mtime = 1700000000 + i;
                    ExifData ex;
                    ex.ok = true;
                    ex.takenAt = QStringLiteral("2026-05-%1 10:00:00").arg(i + 1, 2, 10, QLatin1Char('0'));
                    ex.cameraModel = QStringLiteral("Camera %1").arg(i % 3);
                    ex.iso = 100 * ((i % 4) + 1);
                    const int id = seedRepo.insertFile(fid, fi, ex, true, nowIso());
                    LibraryFileLabels lbl = fileLabels(fi.filename, ex);
                    QVector<LibraryVersion> vers = {mergeVersion(0, QString(), nullptr, ex)};
                    seedRepo.storeLibrary(id, QStringLiteral("fp"), lbl, vers);
                }
                seedRepo.commitTransaction();
                seedRepo.close();
            }

            PhotoRepository roRepo(QStringLiteral("smoke-phase2-ro"));
            CHECK(roRepo.open(httpDb, /*readOnly=*/true),
                  "open(readOnly=true) succeeds");
            CHECK(roRepo.dataVersion() >= 0,
                  "PRAGMA data_version is readable on a read-only connection");
            roRepo.close();

            ServiceConfig cfg;
            cfg.bindAddress = QStringLiteral("127.0.0.1");
            cfg.httpPort = 0; // HttpServer expects a nonzero port.
            // Reserve an available loopback port temporarily.
            quint16 freePort = 0;
            {
                QTcpServer probe;
                if (probe.listen(QHostAddress::LocalHost, 0))
                    freePort = probe.serverPort();
            }
            cfg.httpPort = freePort;
            HttpServer server(cfg, &reg);
            CHECK(freePort > 0 && server.start(), "HttpServer starts listening on loopback");

            auto readHttpResponse = [](QTcpSocket& sock, QByteArray& raw) -> bool {
                QElapsedTimer t;
                t.start();
                while (t.elapsed() < 5000) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                    raw += sock.readAll();
                    const int hdrEnd = raw.indexOf("\r\n\r\n");
                    if (hdrEnd >= 0) {
                        const QByteArray hdr = raw.left(hdrEnd);
                        int cl = 0;
                        for (const QByteArray& line : hdr.split('\n')) {
                            const QByteArray l = line.trimmed();
                            if (l.toLower().startsWith("content-length:"))
                                cl = l.mid(l.indexOf(':') + 1).trimmed().toInt();
                        }
                        if (raw.size() >= hdrEnd + 4 + cl)
                            return true;
                    }
                    sock.waitForReadyRead(20);
                }
                return false;
            };

            QTcpSocket client;
            client.connectToHost(QHostAddress::LocalHost, server.port());
            bool connected = false;
            for (int i = 0; i < 50 && !connected; ++i) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                connected = (client.state() == QAbstractSocket::ConnectedState);
            }
            CHECK(connected, "TCP client connects to HttpServer");

            // Request /healthz with keep-alive.
            client.write("GET /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
            client.flush();
            QByteArray r1;
            CHECK(readHttpResponse(client, r1) && r1.startsWith("HTTP/1.1 200 OK")
                  && r1.toLower().contains("connection: keep-alive"),
                  "First request (/healthz) keeps the connection alive");

            // Request /api/v1/library on the same socket. Check worker, gzip, and ETag.
            client.write("GET /api/v1/library?page_size=50 HTTP/1.1\r\nHost: 127.0.0.1\r\nAccept-Encoding: gzip\r\n\r\n");
            client.flush();
            QByteArray r2;
            const bool gotR2 = readHttpResponse(client, r2);
            QByteArray catEtag;
            QByteArray catRev;
            if (gotR2) {
                for (const QByteArray& line : r2.left(r2.indexOf("\r\n\r\n")).split('\n')) {
                    const QByteArray l = line.trimmed();
                    if (l.toLower().startsWith("etag:"))
                        catEtag = l.mid(l.indexOf(':') + 1).trimmed();
                    else if (l.toLower().startsWith("x-catalog-revision:"))
                        catRev = l.mid(l.indexOf(':') + 1).trimmed();
                }
            }
            CHECK(gotR2 && r2.startsWith("HTTP/1.1 200 OK")
                  && r2.toLower().contains("content-encoding: gzip")
                  && !catEtag.isEmpty() && !catRev.isEmpty(),
                  "Second request (/api/v1/library) reuses the socket and returns gzip and cache headers");

            // Index status exposes the same catalog revision.
            client.write("GET /api/v1/index/status HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
            client.flush();
            QByteArray r2Status;
            const bool gotR2Status = readHttpResponse(client, r2Status);
            const QJsonObject idxStatusObj = gotR2Status
                ? QJsonDocument::fromJson(r2Status.mid(r2Status.indexOf("\r\n\r\n") + 4)).object()
                : QJsonObject();
            CHECK(gotR2Status && r2Status.startsWith("HTTP/1.1 200 OK")
                  && idxStatusObj.value(QStringLiteral("catalog_revision")).toString().toLatin1() == catRev,
                  "/api/v1/index/status and /api/v1/library expose the same catalog_revision");
            const QJsonObject catalogCounts = idxStatusObj.value(QStringLiteral("catalog")).toObject();
            CHECK(catalogCounts.value(QStringLiteral("photos_present")).toInt(-1) == 15
                  && catalogCounts.value(QStringLiteral("videos_present")).toInt(-1) == 0,
                  "index status: catalog counts exist even without a scan pass");

            // If-None-Match returns 304 Not Modified with an empty body.
            client.write("GET /api/v1/library?page_size=50 HTTP/1.1\r\nHost: 127.0.0.1\r\nIf-None-Match: " + catEtag + "\r\n\r\n");
            client.flush();
            QByteArray r2NotMod;
            const bool gotR2NotMod = readHttpResponse(client, r2NotMod);
            CHECK(gotR2NotMod && r2NotMod.startsWith("HTTP/1.1 304 Not Modified"),
                  "/api/v1/library with If-None-Match returns 304 Not Modified");

            // Check change-feed ETag, 304, and index status.
            client.write("GET /api/v1/library/changes?limit=2 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
            client.flush();
            QByteArray rChg;
            const bool gotChg = readHttpResponse(client, rChg);
            QByteArray chgEtag;
            if (gotChg) {
                for (const QByteArray& line : rChg.left(rChg.indexOf("\r\n\r\n")).split('\n')) {
                    const QByteArray l = line.trimmed();
                    if (l.toLower().startsWith("etag:"))
                        chgEtag = l.mid(l.indexOf(':') + 1).trimmed();
                }
            }
            const QJsonObject chgObj = gotChg
                ? QJsonDocument::fromJson(rChg.mid(rChg.indexOf("\r\n\r\n") + 4)).object() : QJsonObject();
            const QByteArray wantEtag = "\"chg-" + chgObj.value(QStringLiteral("catalog_id")).toString().toLatin1()
                + "-" + QByteArray::number(chgObj.value(QStringLiteral("high_water")).toInteger()) + "\"";
            CHECK(gotChg && rChg.startsWith("HTTP/1.1 200 OK") && chgEtag == wantEtag
                  && chgObj.value(QStringLiteral("items")).toArray().size() == 2
                  && chgObj.value(QStringLiteral("next")).isObject(),
                  "changes: GET /api/v1/library/changes -> 200, ETag chg-<catalog_id>-<high_water>, next");
            client.write("GET /api/v1/library/changes?limit=2 HTTP/1.1\r\nHost: 127.0.0.1\r\nIf-None-Match: " + chgEtag + "\r\n\r\n");
            client.flush();
            QByteArray rChg304;
            CHECK(readHttpResponse(client, rChg304) && rChg304.startsWith("HTTP/1.1 304 Not Modified"),
                  "changes: If-None-Match -> 304");
            client.write("GET /api/v1/library/changes?limit=0 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
            client.flush();
            QByteArray rChgBad;
            CHECK(readHttpResponse(client, rChgBad) && rChgBad.startsWith("HTTP/1.1 400"),
                  "Changes: invalid limit yields 400 bad_request");
            client.write("GET /api/v1/index/status HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
            client.flush();
            QByteArray rChgStatus;
            const bool gotChgStatus = readHttpResponse(client, rChgStatus);
            const QJsonObject chgStatus = gotChgStatus
                ? QJsonDocument::fromJson(rChgStatus.mid(rChgStatus.indexOf("\r\n\r\n") + 4)).object() : QJsonObject();
            CHECK(chgStatus.value(QStringLiteral("catalog_id")) == chgObj.value(QStringLiteral("catalog_id"))
                  && chgStatus.value(QStringLiteral("high_water")) == chgObj.value(QStringLiteral("high_water")),
                  "Changes: index status exposes catalog_id and high_water");

            // Request library facets on the same socket and check single-pass counts.
            client.write("GET /api/v1/library/facets HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
            client.flush();
            QByteArray r3;
            const bool gotR3 = readHttpResponse(client, r3);
            const QByteArray r3Body = gotR3 ? r3.mid(r3.indexOf("\r\n\r\n") + 4) : QByteArray();
            const QJsonObject facetsObj = QJsonDocument::fromJson(r3Body).object();
            CHECK(gotR3 && r3.startsWith("HTTP/1.1 200 OK")
                  && facetsObj.value(QStringLiteral("cameras")).toArray().size() == 3
                  && facetsObj.value(QStringLiteral("rejected")).toObject().value(QStringLiteral("all")).toInt() == 15,
                  "Single-pass library facets return correct counts");

            // Request the thumbnail twice and verify caching and 304 Not Modified.
            const QByteArray thumbReq = "GET /api/v1/thumbnail?path=" + QUrl::toPercentEncoding(jpgPath) +
                                        " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
            client.write(thumbReq);
            client.flush();
            QByteArray r4;
            const bool gotR4 = readHttpResponse(client, r4);
            QByteArray etag;
            if (gotR4) {
                for (const QByteArray& line : r4.left(r4.indexOf("\r\n\r\n")).split('\n')) {
                    const QByteArray l = line.trimmed();
                    if (l.toLower().startsWith("etag:"))
                        etag = l.mid(l.indexOf(':') + 1).trimmed();
                }
            }
            CHECK(gotR4 && r4.startsWith("HTTP/1.1 200 OK") && !etag.isEmpty()
                  && r4.toLower().contains("cache-control:"),
                  "Thumbnail response includes ETag and Cache-Control");

            const QByteArray variantReq = "GET /api/v1/thumbnail/variant?path=" +
                QUrl::toPercentEncoding(jpgPath) + "&edge=800 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
            client.write(variantReq);
            client.flush();
            QByteArray variantResponse;
            const bool gotVariant = readHttpResponse(client, variantResponse);
            const auto variantBody = variantResponse.mid(variantResponse.indexOf("\r\n\r\n") + 4);
            CHECK(gotVariant && variantResponse.startsWith("HTTP/1.1 200 OK")
                  && QImage::fromData(variantBody, "JPEG").size() == QSize(640, 480)
                  && QImage::fromData(r4.mid(r4.indexOf("\r\n\r\n") + 4), "JPEG").size() == QSize(400, 300),
                  "thumbnail variant preserves additional detail without upscaling the source");

            const QByteArray thumb304Req = "GET /api/v1/thumbnail?path=" + QUrl::toPercentEncoding(jpgPath) +
                                           " HTTP/1.1\r\nHost: 127.0.0.1\r\nIf-None-Match: " + etag + "\r\nConnection: close\r\n\r\n";
            client.write(thumb304Req);
            client.flush();
            QByteArray r5;
            const bool gotR5 = readHttpResponse(client, r5);
            CHECK(gotR5 && r5.startsWith("HTTP/1.1 304 Not Modified"),
                  "/api/v1/thumbnail with If-None-Match returns 304 Not Modified");

            client.close();
            server.stop();
            reg.stopAll();
        }

        // 14) Phase 3 covers FTS5 filename search, keyset pagination, watcher
        // exclusions and incremental updates, and cooperative Indexer cancellation.
        {
            const QString p3Root = base + QStringLiteral("/phase3_root");
            QDir().mkpath(p3Root + QStringLiteral("/2026/sub"));
            QDir().mkpath(p3Root + QStringLiteral("/.git/objects"));
            QDir().mkpath(p3Root + QStringLiteral("/@eaDir/thumbs"));
            QDir().mkpath(p3Root + QStringLiteral("/#recycle/old"));
            const QString p3Root2 = base + QStringLiteral("/phase3_root2");
            QDir().mkpath(p3Root2 + QStringLiteral("/dirA"));

            // FolderWatcher exclusions and incremental updates
            CHECK(FolderWatcher::isIgnoredDirectoryName(QStringLiteral(".git")),
                  "FolderWatcher ignores .git");
            CHECK(FolderWatcher::isIgnoredDirectoryName(QStringLiteral(".snapshots")),
                  "FolderWatcher ignores .snapshots");
            CHECK(FolderWatcher::isIgnoredDirectoryName(QStringLiteral("@eaDir")),
                  "FolderWatcher ignores @eaDir");
            CHECK(FolderWatcher::isIgnoredDirectoryName(QStringLiteral("#recycle")),
                  "FolderWatcher ignores #recycle");
            CHECK(FolderWatcher::isIgnoredDirectoryName(QStringLiteral("$RECYCLE.BIN")),
                  "FolderWatcher ignores $RECYCLE.BIN");
            CHECK(FolderWatcher::isIgnoredDirectoryName(QStringLiteral("System Volume Information")),
                  "FolderWatcher ignores System Volume Information");
            CHECK(!FolderWatcher::isIgnoredDirectoryName(QStringLiteral("2026")),
                  "FolderWatcher watches 2026");

#ifdef Q_OS_LINUX
            {
                FolderWatcher watcher(50, 2000);
                watcher.setTargets({{1, p3Root, true}});
                // Expect three watches for root, year, and subfolder.
                CHECK(watcher.statusJson().value(QStringLiteral("watches")).toInt() == 3,
                      "FolderWatcher skips .git, @eaDir, and #recycle");
                // Reapplying the same target preserves all three watches.
                watcher.setTargets({{1, p3Root, true}});
                CHECK(watcher.statusJson().value(QStringLiteral("watches")).toInt() == 3,
                      "Identical targets keep all three watches");
                // Adding a second target adds two watches.
                watcher.setTargets({{1, p3Root, true}, {2, p3Root2, true}});
                CHECK(watcher.statusJson().value(QStringLiteral("watches")).toInt() == 5,
                      "Incremental addition grows to five watches");
                // Removing the first target leaves only two watches.
                watcher.setTargets({{2, p3Root2, true}});
                CHECK(watcher.statusJson().value(QStringLiteral("watches")).toInt() == 2,
                      "Incremental removal leaves two watches");
            }
#endif

            // Test v9 FTS5 and keyset pagination with duplicate and NULL dates.
            const QString p3Db = base + QStringLiteral("/phase3.db");
            PhotoRepository p3Repo(QStringLiteral("smoke-phase3"));
            CHECK(p3Repo.open(p3Db), "Open v9 database for FTS5");
            const int fId = p3Repo.addFolder(p3Root, p3Root, QVariant(), true, false, QVariant(), nowIso());

            struct SeedSpec { QString name; QVariant takenAt; };
            const QVector<SeedSpec> specs = {
                {QStringLiteral("IMG_2026_Sunset.jpg"), QStringLiteral("2026-05-01T10:00:00")},
                {QStringLiteral("IMG_2026_Sunrise.jpg"), QStringLiteral("2026-05-01T10:00:00")}, // Repeated taken_at
                {QStringLiteral("Portrait_Studio.ARW"), QStringLiteral("2026-05-02T12:00:00")},
                {QStringLiteral("ab.jpg"),              QStringLiteral("2026-05-03T12:00:00")},
                {QStringLiteral("quote\"test.jpg"),     QStringLiteral("2026-05-04T12:00:00")},
                {QStringLiteral("nodate_one.jpg"),      QVariant()}, // NULL taken_at
                {QStringLiteral("nodate_two.jpg"),      QVariant()}, // NULL taken_at
            };
            p3Repo.beginTransaction();
            for (int i = 0; i < specs.size(); ++i) {
                FileInfo fi;
                fi.path = p3Root + QLatin1Char('/') + specs[i].name;
                fi.directory = p3Root;
                fi.filename = specs[i].name;
                fi.extension = QStringLiteral(".jpg");
                fi.fileType = QStringLiteral("jpeg");
                fi.size = 500 + i;
                fi.mtime = 1700001000 + i;
                ExifData ex;
                ex.ok = true;
                ex.takenAt = specs[i].takenAt;
                ex.cameraModel = QStringLiteral("CamP3");
                const int id = p3Repo.insertFile(fId, fi, ex, true, nowIso());
                LibraryFileLabels lbl = fileLabels(fi.filename, ex);
                QVector<LibraryVersion> vers = {mergeVersion(0, QString(), nullptr, ex)};
                p3Repo.storeLibrary(id, QStringLiteral("fp3"), lbl, vers);
            }
            p3Repo.commitTransaction();

            // Check trigram search, short-string fallback, and quote escaping.
            {
                LibraryFilter fSun;
                fSun.filename = QStringLiteral("sunset");
                const QJsonObject rSun = p3Repo.libraryList(fSun, 1, 50);
                CHECK(rSun.value(QStringLiteral("total")).toInt() == 1
                      && rSun.value(QStringLiteral("items")).toArray().first().toObject()
                             .value(QStringLiteral("filename")).toString() == QLatin1String("IMG_2026_Sunset.jpg"),
                      "FTS5 trigram finds one filename match for 'sunset'");

                LibraryFilter fShort;
                fShort.filename = QStringLiteral("ab");
                const QJsonObject rShort = p3Repo.libraryList(fShort, 1, 50);
                CHECK(rShort.value(QStringLiteral("total")).toInt() == 1,
                      "A two-character filename uses instr and returns one match");

                LibraryFilter fQuote;
                fQuote.filename = QStringLiteral("quote\"t");
                const QJsonObject rQuote = p3Repo.libraryList(fQuote, 1, 50);
                CHECK(rQuote.value(QStringLiteral("total")).toInt() == 1,
                      "FTS5 escapes double quotes");

                const QJsonObject facetsSun = p3Repo.libraryFacets(fSun);
                CHECK(facetsSun.value(QStringLiteral("rejected")).toObject()
                          .value(QStringLiteral("all")).toInt() == 1,
                      "libraryFacets uses the FTS5 filename filter");
            }

            // Compare keyset and offset pagination.
            {
                LibraryFilter allFilter;
                const QJsonObject fullPage = p3Repo.libraryList(allFilter, 1, 50);
                QVector<int> expectedIds;
                for (const QJsonValue& v : fullPage.value(QStringLiteral("items")).toArray())
                    expectedIds.append(v.toObject().value(QStringLiteral("id")).toInt());
                CHECK(expectedIds.size() == 7, "Complete libraryList contains seven photos");

                QVector<int> cursorIds;
                QString cursor;
                int rounds = 0;
                while (rounds < 20) {
                    ++rounds;
                    bool valid = false;
                    const QJsonObject pageObj = p3Repo.libraryList(
                        allFilter, 1, 2, cursor, &valid, /*skipTotal=*/!cursor.isEmpty());
                    CHECK(valid, "Accept a valid cursor");
                    if (!cursor.isEmpty())
                        CHECK(!pageObj.contains(QStringLiteral("total")),
                              "skipTotal=true omits the total field");
                    for (const QJsonValue& v : pageObj.value(QStringLiteral("items")).toArray())
                        cursorIds.append(v.toObject().value(QStringLiteral("id")).toInt());
                    const bool hasMore = pageObj.value(QStringLiteral("has_more")).toBool();
                    const QJsonValue nextVal = pageObj.value(QStringLiteral("next_cursor"));
                    if (!hasMore) {
                        CHECK(nextVal.isNull(), "Final page returns null next_cursor");
                        break;
                    }
                    cursor = nextVal.toString();
                    CHECK(!cursor.isEmpty(), "Intermediate page returns nonempty next_cursor");
                }
                CHECK(cursorIds == expectedIds,
                      "Keyset pagination returns all seven rows, including repeated and NULL dates");

                bool badValid = true;
                p3Repo.libraryList(allFilter, 1, 2, QStringLiteral("!!!not-valid!!!"), &badValid);
                CHECK(!badValid, "Invalid cursor sets cursorValid=false");

                // Compare cached LibraryIdList results with libraryList SQL.
                const LibraryIdList cachedIds = p3Repo.libraryIdList(allFilter);
                CHECK(cachedIds.ids == expectedIds,
                      "libraryIdList matches libraryList SQL ordering");
                QVector<int> cachedPageIds;
                QString cachedCur;
                for (int p = 1; p <= 4; ++p) {
                    bool cv = false;
                    const QJsonObject cp = p3Repo.libraryListFromCache(cachedIds, p, 2, QString(), &cv);
                    const QJsonObject sp = p3Repo.libraryList(allFilter, p, 2);
                    CHECK(cv && cp == sp, "libraryListFromCache matches libraryList SQL");
                    for (const QJsonValue& v : cp.value(QStringLiteral("items")).toArray())
                        cachedPageIds.append(v.toObject().value(QStringLiteral("id")).toInt());
                    if (p == 1)
                        cachedCur = cp.value(QStringLiteral("next_cursor")).toString();
                }
                CHECK(cachedPageIds == expectedIds,
                      "Offset pagination via LibraryIdList returns all seven photos");
                {
                    bool cv = false;
                    bool miss = true;
                    const QJsonObject cp2 = p3Repo.libraryListFromCache(cachedIds, 1, 2, cachedCur, &cv, false, &miss);
                    const QJsonObject sp2 = p3Repo.libraryList(allFilter, 1, 2, cachedCur);
                    CHECK(cv && !miss && cp2 == sp2,
                          "Cursor pagination via LibraryIdList matches SQL");
                }

                // Verify libraryListJson prefetches the next page.
                {
                    QJsonObject pfParams;
                    pfParams[QStringLiteral("db_path")] = p3Db;
                    pfParams[QStringLiteral("roots")] = QJsonArray{p3Root};
                    pfParams[QStringLiteral("xmp")] = QJsonObject{{QStringLiteral("enabled"), true}};
                    pfParams[QStringLiteral("watch")] = QJsonObject{
                        {QStringLiteral("scan_on_startup"), false},
                        {QStringLiteral("interval_ms"), 0},
                        {QStringLiteral("realtime"), false},
                    };
                    PhotoModule pfMod(QStringLiteral("photo-prefetch"), pfParams);
                    CHECK(pfMod.start(), "PhotoModule starts prefetch");
                    for (int p = 1; p <= 4; ++p) {
                        bool okJson = false;
                        const QByteArray raw = pfMod.libraryListJson(allFilter, p, 2, QString(), &okJson);
                        const QJsonObject parsed = QJsonDocument::fromJson(raw).object();
                        const QJsonObject expected = pfMod.libraryList(allFilter, p, 2);
                        CHECK(okJson && parsed == expected,
                              "libraryListJson with prefetch matches libraryList");
                    }
                    pfMod.stop();
                }
            }

            // Check cooperative Indexer cancellation.
            {
                writeBytes(p3Root + QStringLiteral("/2026/c1.jpg"), 120);
                writeBytes(p3Root + QStringLiteral("/2026/c2.jpg"), 130);
                Indexer cancelIdx(&p3Repo, nullptr, {p3Root}, 2000);
                auto token = std::make_shared<std::atomic_bool>(true);
                cancelIdx.setCancelToken(token);
                const int cancelRun = cancelIdx.run(IndexMode::Incremental, {fId}, QStringLiteral("api"));
                CHECK(cancelRun > 0, "Cancelled Indexer records a run");
                const QJsonObject lr = p3Repo.latestRun();
                CHECK(lr.value(QStringLiteral("state")).toString() == QLatin1String("interrupted"),
                      "Cancelled run finishes in state='interrupted'");
                CHECK(lr.value(QStringLiteral("files_missing")).toInt() == 0
                      && lr.value(QStringLiteral("files_unavailable")).toInt() == 0,
                      "Cancellation marks no files missing or unavailable");
            }

            p3Repo.close();
        }
    }
    QDir(base).removeRecursively();

    std::printf(failures ? "\n%d test(s) failed\n" : "\nAll tests passed\n", failures);
    return failures ? 1 : 0;
}
