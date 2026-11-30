/*
 * morfPhoto
 * Copyright (C) 2026 morfredus
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once
#include <QHash>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVector>

#include "morfphoto/PhotoTypes.h"

// -----------------------------------------------------------------------------
// Library metadata: EXIF and XMP combined for each version of a photo.
//
// A photo can have one or more VERSIONS (darktable virtual copies), each with its own
// `.xmp` sidecar. morfPhoto only READS them and never writes to them. These are pure
// functions with no database or disk access, so they remain easy to test.
// -----------------------------------------------------------------------------
namespace morfphoto {

// Sidecar properties, keyed by `prefix:name` (dc:subject, xmp:Rating, etc.).
struct SidecarData {
    bool ok = false;
    QHash<QString, QStringList> properties;
};

// A photo version after EXIF and XMP are combined.
struct LibraryVersion {
    int         version = 0;
    bool        copy = false;
    QString     sidecar;              // sidecar path, empty if there is none
    int         rating = 0;           // 0 to 5; 0 if rejected
    bool        rejected = false;
    int         labels = 0;           // red 1, yellow 2, green 4, blue 8, purple 16
    QVariant    edited;               // bool, or empty if unknown
    QVariant    takenAt;
    QVariant    latitude;
    QVariant    longitude;
    QVariant    title;
    QVariant    description;
    QVariant    creator;
    QVariant    rights;
    QVariant    versionName;
    QVariant    publisher;
    QVariant    notes;
    QStringList keywords;             // levels separated by `|`
    QJsonObject rawXmp;
};

// File labels, matching the values offered by the client.
struct LibraryFileLabels {
    QString kind;
    QString extension;
    QString camera;
    QString bodyKey;
    QString bodySerial;
    QString iso;
    QString aperture;
    QString focal;
    QString shutter;
};

// Filters for GET /api/v1/library. Empty lists mean no filter.
struct LibraryFilter {
    int         minRating = 0;
    QString     rejected;             // "" | all | hide | only
    QString     edited;               // "" | all | edited | unedited
    int         labels = 0;
    bool        unlabeled = false;
    QStringList kinds, cameras, bodies, lenses, keywords, iso, aperture, focal, shutter;
    QString     takenFrom, takenTo;   // YYYY-MM-DD
    QString     folderPath;
    bool        recursive = false;
    QString     filename;
};

// Extensions read only when the library is enabled.
bool isExtendedImageExtension(const QString& extension);

// Attach a directory's sidecars to its images and calculate their fingerprints.
void assignSidecars(QVector<FileInfo>& files, const QHash<QString, QVector<SidecarRef>>& byDirectory);

SidecarData parseSidecar(const QByteArray& bytes);

// Combine a sidecar (if present) with the metadata in the image file.
LibraryVersion mergeVersion(int version, const QString& sidecarPath, const SidecarData* sidecar,
                            const ExifData& base);

LibraryFileLabels fileLabels(const QString& filename, const ExifData& base);

// Decimal rounding matches the client: half-up on the exact binary value.
QString decimalLabel(double value, int places);
QString shutterLabel(double seconds);

} // namespace morfphoto
