/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <memory>
#include <vector>
#include <QHash>
#include <QSize>
#include <QStringList>
#include "morfphoto/PhotoTypes.h"

class QProcess;

// -----------------------------------------------------------------------------
// ExifExtractor: wrapper around ExifTool.
//
// ExifTool runs in persistent mode (`-stay_open True -@ -`): starting a process for
// each file would be costly for a library with tens of thousands of images. Keep one
// process open and send files one at a time by writing arguments to stdin followed by
// a numbered `-execute`; ExifTool responds with the file JSON and a `{readyN}` marker.
//
// Authority: this class RETURNS values exactly as ExifTool presents them. It does
// not correct, round, or group them. Dates are requested in ISO format (`-d`) so
// `taken_year` works without changing the timestamp. Shutter speed is retained in
// both readable (`1/250`) and numeric form; neither overwrites the other.
//
// Not designed for concurrent use: one extractor (and ExifTool process) per indexing thread.
// -----------------------------------------------------------------------------
namespace morfphoto {

class ExifExtractor {
public:
    ExifExtractor(QString binary, bool stayOpen);
    ~ExifExtractor();

    // Also request library fields (keywords, label, serial number, etc.).
    void setLibraryTags(bool enabled);

    void open();     // start the persistent process (idempotent)
    void close();    // stop the process cleanly

    // Check that ExifTool is reachable by running `binary -ver`. Static so the service
    // can probe the dependency ONCE at startup and report a missing binary clearly,
    // instead of silently failing for every file (photos indexed with null metadata).
    // On success, `detail` receives the version (e.g. `ExifTool 12.76`); otherwise,
    // it receives the cause of the failure.
    static bool probe(const QString& binary, QString* detail = nullptr);

    // Read a file's metadata. `ok` is true on success; otherwise `error` describes the
    // failure (the runner logs it and continues the pass).
    ExifData extract(const QString& path, QString* error);
    QHash<QString, QPair<ExifData, QString>> extractBatch(const QStringList& paths, int workers);

    // Map ExifTool JSON output to ExifData. Static and public so it can be tested
    // without launching ExifTool (the fragile core of preserving raw values).
    static ExifData mapTags(const QString& json, QString* error);
    static QSize originalSize(const QJsonObject& tags, bool raw);
    static QSize sensorSize(const QJsonObject& tags, bool raw);

    // Position of the `{readyN}` marker if it occupies an entire line in the stay_open
    // stream, otherwise -1. Public for testing (a filename must not spoof the marker).
    static int markerPos(const QByteArray& buf, const QByteArray& marker);

private:
    void closeProc();
    void restartProc();
    QString readPersistent(const QString& path, QString* error);
    QString readOnce(const QString& path, QString* error);

    QString    m_binary;
    bool       m_stayOpen;
    QProcess*  m_proc = nullptr;
    int        m_counter = 0;   // number -execute commands for synchronization
    bool       m_libraryTags = false;
    // One thread per batch lane, owning that lane's extractor: a QProcess must be
    // created, used and closed on one thread (ExifExtractor.cpp, extractBatch()).
    struct Lane;
    std::vector<std::unique_ptr<Lane>> m_lanes;
};

} // namespace morfphoto
