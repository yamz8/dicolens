#include "archive.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QUuid>

#include <limits>
#include <sys/file.h>
#include <unistd.h>

namespace {

QString base() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + "/dicolens/unpacked";
}

QString mine() {
    return base() + "/" + QString::number(QCoreApplication::applicationPid());
}

const auto OwnerOnly = QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner;

// Held for the life of the process, so a later run can tell this one is
// still using the folder even after the process id has been reused.
QFile lockFile;

bool holdLock() {
    if (lockFile.isOpen())
        return true;
    if (!QDir().mkpath(mine()) || !QFile::setPermissions(mine(), OwnerOnly))
        return false;
    lockFile.setFileName(mine() + "/.lock");
    if (!lockFile.open(QIODevice::ReadWrite))
        return false;
    if (flock(lockFile.handle(), LOCK_EX | LOCK_NB) != 0) {
        lockFile.close();
        return false;
    }
    return true;
}

// True when some live process holds the folder's lock. A crashed run
// releases it, and a reused process id does not take it up.
bool lockedByOther(const QString &dir) {
    QFile file(dir + "/.lock");
    if (!file.exists())
        return false;
    if (!file.open(QIODevice::ReadWrite))
        return true;
    const bool held = flock(file.handle(), LOCK_EX | LOCK_NB) != 0;
    if (!held)
        flock(file.handle(), LOCK_UN);
    return held;
}

qint64 directoryBytes(const QString &dir) {
    qint64 total = 0;
    QDirIterator it(dir, QDir::Files | QDir::NoSymLinks | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        total += it.fileInfo().size();
        if (total < 0)
            return std::numeric_limits<qint64>::max();
    }
    return total;
}

void removeSymlinks(const QString &dir) {
    QDirIterator it(dir, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System, QDirIterator::Subdirectories);
    QStringList links;
    while (it.hasNext()) {
        it.next();
        if (it.fileInfo().isSymLink())
            links << it.filePath();
    }
    for (const QString &link : links)
        QFile::remove(link);
}

}

namespace Archive {

bool isZip(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QByteArray magic = file.read(4);
    return magic == QByteArray("PK\x03\x04", 4) || magic == QByteArray("PK\x05\x06", 4);
}

QString unpack(const QString &path, QString *error, const std::atomic<bool> *cancel) {
    auto fail = [&](const char *reason) {
        if (error)
            *error = reason;
        return QString();
    };
    const QString tool = QStandardPaths::findExecutable("bsdtar");
    if (tool.isEmpty())
        return fail(QT_TRANSLATE_NOOP("dicolens", "Opening a zip file needs bsdtar, from libarchive"));
    if (!holdLock())
        return fail(QT_TRANSLATE_NOOP("dicolens", "There's nowhere private to unpack the zip file"));
    // Each archive gets its own folder, so two open at once don't mix.
    const QString dir = mine() + "/" + QUuid::createUuid().toString(QUuid::Id128);
    if (!QDir().mkpath(dir) || !QFile::setPermissions(dir, OwnerOnly))
        return fail(QT_TRANSLATE_NOOP("dicolens", "There's nowhere to unpack the zip file"));
    QProcess process;
    // bsdtar won't write outside the folder without -P. Links it extracts
    // are removed afterwards, so nothing here follows one out.
    process.start(tool, {"-x", "-f", path, "-C", dir});
    if (!process.waitForStarted(10000)) {
        QDir(dir).removeRecursively();
        return fail(QT_TRANSLATE_NOOP("dicolens", "The zip file can't be unpacked"));
    }
    // A hospital download is a few gigabytes. More than this, or ten
    // minutes, is a bomb or a hang, not a scan.
    constexpr qint64 Cap = 32ll << 30;
    constexpr int LimitMs = 10 * 60 * 1000;
    QElapsedTimer timer;
    timer.start();
    while (!process.waitForFinished(200)) {
        const bool stop = (cancel && *cancel) || timer.elapsed() > LimitMs || directoryBytes(dir) > Cap;
        if (!stop)
            continue;
        process.kill();
        process.waitForFinished(1000);
        QDir(dir).removeRecursively();
        if (cancel && *cancel)
            return fail(QT_TRANSLATE_NOOP("dicolens", "The zip file can't be unpacked"));
        if (timer.elapsed() > LimitMs)
            return fail(QT_TRANSLATE_NOOP("dicolens", "Unpacking the zip file took too long"));
        return fail(QT_TRANSLATE_NOOP("dicolens", "The zip file is too large to unpack"));
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        QDir(dir).removeRecursively();
        return fail(QT_TRANSLATE_NOOP("dicolens", "The zip file can't be unpacked"));
    }
    removeSymlinks(dir);
    if (directoryBytes(dir) > Cap) {
        QDir(dir).removeRecursively();
        return fail(QT_TRANSLATE_NOOP("dicolens", "The zip file is too large to unpack"));
    }
    return dir;
}

void cleanUp(bool includingThisRun) {
    holdLock();
    QDir root(base());
    const QString own = QFileInfo(mine()).fileName();
    for (const QString &name : root.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        const QString dir = root.filePath(name);
        if (name == own) {
            if (includingThisRun) {
                flock(lockFile.handle(), LOCK_UN);
                lockFile.close();
                QDir(dir).removeRecursively();
            }
            continue;
        }
        // No lock, or a lock nobody holds: the run that made it has ended.
        if (!lockedByOther(dir))
            QDir(dir).removeRecursively();
    }
}

}
