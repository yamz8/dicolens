#pragma once

#include <QString>
#include <atomic>

// Scans that come as a zip, as hospital portals hand them out, are unpacked
// into a folder of this run's own and read from there.
namespace Archive {

bool isZip(const QString &path);

// The folder the archive was unpacked into, or empty, with a reason in
// English. bsdtar does the unpacking, which keeps every file inside it.
// cancel, when set, stops an unpack still going; a zip that claims more
// than the cap, or takes too long, is refused rather than filling the disk.
QString unpack(const QString &path, QString *error = nullptr, const std::atomic<bool> *cancel = nullptr);

// Removes this run's unpacked files, and any left by runs that have ended,
// including one whose process id was reused.
void cleanUp(bool includingThisRun);

}
