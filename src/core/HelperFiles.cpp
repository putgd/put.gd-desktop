#include "HelperFiles.h"
#include <QCryptographicHash>
#include <QScopeGuard>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#ifdef Q_OS_UNIX
#include <dlfcn.h>
#endif
namespace putgd::helperfiles {
namespace {
#ifdef Q_OS_UNIX
QString hexDigest(const unsigned char* bytes, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    QByteArray hex(qsizetype(len * 2), Qt::Uninitialized);
    char* dst = hex.data();
    for (size_t i = 0; i < len; ++i) {
        dst[i * 2] = kHex[bytes[i] >> 4];
        dst[i * 2 + 1] = kHex[bytes[i] & 0x0Fu];
    }
    return QString::fromLatin1(hex);
}

struct gcry_md_handle;
using GcryMdHd = gcry_md_handle*;

// Uses SHA-256 from libgcrypt.so.20 ONLY when it is already mapped in this process (RTLD_NOLOAD)
// AND already initialized by another owner such as libsecret-1 (GCRYCTL_INITIALIZATION_FINISHED_P != 0).
// Never loads an unmapped shared library and never starts libgcrypt initialization itself: when
// libgcrypt.so.20 is absent (e.g. Fedora/Nix where libsecret uses GnuTLS) or not yet initialized
// (e.g. a session that has not touched the keychain), helperfiles::digest falls back to
// QCryptographicHash::Sha256 and re-checks on later calls.
//
// Threading note: libgcrypt >= 1.6 is thread-safe for per-handle message digests
// (gcry_md_open/write/read/close) once GCRYCTL_INITIALIZATION_FINISHED has run. Requiring
// GCRYCTL_INITIALIZATION_FINISHED_P != 0 before calling gcry_check_version avoids racing another
// thread's first-time libgcrypt initialization, and initMu serializes this module's one-time
// symbol lookup and self-check.
struct GcryptSha256 {
    using ControlFn = unsigned int (*)(int, ...);
    using CheckVersionFn = const char* (*)(const char*);
    using MapNameFn = int (*)(const char*);
    using AlgoDlenFn = unsigned int (*)(int);
    using MdOpenFn = unsigned int (*)(GcryMdHd*, int, unsigned int);
    using MdWriteFn = void (*)(GcryMdHd, const void*, size_t);
    using MdReadFn = unsigned char* (*)(GcryMdHd, int);
    using MdCloseFn = void (*)(GcryMdHd);

    void* handle = nullptr;
    MdOpenFn mdOpen = nullptr;
    MdWriteFn mdWrite = nullptr;
    MdReadFn mdRead = nullptr;
    MdCloseFn mdClose = nullptr;
    int algo = 0;

    bool ready() const noexcept { return algo > 0 && mdOpen && mdWrite && mdRead && mdClose; }
};

enum class ProbeResult { NotReadyYet, Ready, PermanentDisable };

ProbeResult probeGcryptSha256(GcryptSha256& out) {
    void* handle = ::dlopen("libgcrypt.so.20", RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
    if (!handle) return ProbeResult::NotReadyYet;
    auto closeOnExit = qScopeGuard([&] { ::dlclose(handle); });

    // ABI-stable enum gcry_ctl_cmds value from <gcrypt.h>: GCRYCTL_INITIALIZATION_FINISHED_P = 39.
    // Query this BEFORE calling gcry_check_version so we never trigger libgcrypt initialization.
    constexpr int kGcryCtlInitializationFinishedP = 39;
    const auto control = reinterpret_cast<GcryptSha256::ControlFn>(::dlsym(handle, "gcry_control"));
    if (!control) return ProbeResult::PermanentDisable;
    if (control(kGcryCtlInitializationFinishedP) == 0) return ProbeResult::NotReadyYet;

    const auto checkVersion = reinterpret_cast<GcryptSha256::CheckVersionFn>(::dlsym(handle, "gcry_check_version"));
    const auto mapName = reinterpret_cast<GcryptSha256::MapNameFn>(::dlsym(handle, "gcry_md_map_name"));
    const auto algoDlen = reinterpret_cast<GcryptSha256::AlgoDlenFn>(::dlsym(handle, "gcry_md_get_algo_dlen"));
    const auto mdOpen = reinterpret_cast<GcryptSha256::MdOpenFn>(::dlsym(handle, "gcry_md_open"));
    const auto mdWrite = reinterpret_cast<GcryptSha256::MdWriteFn>(::dlsym(handle, "gcry_md_write"));
    const auto mdRead = reinterpret_cast<GcryptSha256::MdReadFn>(::dlsym(handle, "gcry_md_read"));
    const auto mdClose = reinterpret_cast<GcryptSha256::MdCloseFn>(::dlsym(handle, "gcry_md_close"));
    if (!checkVersion || !mapName || !algoDlen || !mdOpen || !mdWrite || !mdRead || !mdClose)
        return ProbeResult::PermanentDisable;

    if (!checkVersion("1.6.0")) return ProbeResult::PermanentDisable;
    const int algo = mapName("SHA256");
    if (algo <= 0 || algoDlen(algo) != 32) return ProbeResult::PermanentDisable;

    // One-time FIPS 180-4 self-check on "abc".
    GcryMdHd hd = nullptr;
    if (mdOpen(&hd, algo, 0) != 0 || !hd) return ProbeResult::PermanentDisable;
    const auto closeHd = qScopeGuard([&] { mdClose(hd); });
    mdWrite(hd, "abc", 3);
    const unsigned char* dig = mdRead(hd, algo);
    static constexpr std::array<unsigned char, 32> kAbcSha256 = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
    };
    if (!dig || std::memcmp(dig, kAbcSha256.data(), kAbcSha256.size()) != 0)
        return ProbeResult::PermanentDisable;

    closeOnExit.dismiss();
    out.handle = handle;
    out.mdOpen = mdOpen;
    out.mdWrite = mdWrite;
    out.mdRead = mdRead;
    out.mdClose = mdClose;
    out.algo = algo;
    return ProbeResult::Ready;
}

const GcryptSha256* gcryptSha256() {
    static std::atomic<int> state{0}; // 0 = not yet ready, 1 = ready, 2 = permanently disabled
    static GcryptSha256 api;
    static std::mutex initMu;

    const int cur = state.load(std::memory_order_acquire);
    if (cur == 1) return &api;
    if (cur == 2) return nullptr;

    std::lock_guard<std::mutex> lock(initMu);
    const int again = state.load(std::memory_order_relaxed);
    if (again == 1) return &api;
    if (again == 2) return nullptr;

    const ProbeResult res = probeGcryptSha256(api);
    if (res == ProbeResult::Ready) {
        state.store(1, std::memory_order_release);
        return &api;
    }
    if (res == ProbeResult::PermanentDisable) state.store(2, std::memory_order_release);
    return nullptr;
}

enum class DigestStatus { Ok, Failed, Fallback };

DigestStatus digestWithGcrypt(QFile& file, qint64 size, const std::function<bool()>& stop,
                              QByteArray& buffer, qint64 chunkSize, QString& out) {
    const GcryptSha256* api = gcryptSha256();
    if (!api || !api->ready()) return DigestStatus::Fallback;
    GcryMdHd hd = nullptr;
    if (api->mdOpen(&hd, api->algo, 0) != 0 || !hd) return DigestStatus::Fallback;
    const auto closeHd = qScopeGuard([&] { api->mdClose(hd); });
    qint64 total = 0;
    while (total < size) {
        if (stop && stop()) return DigestStatus::Failed;
        const qint64 want = std::min<qint64>(chunkSize, size - total);
        const qint64 got = file.read(buffer.data(), want);
        if (got <= 0) return DigestStatus::Failed;
        api->mdWrite(hd, buffer.constData(), size_t(got));
        total += got;
    }
    const unsigned char* dig = api->mdRead(hd, api->algo);
    if (!dig) return DigestStatus::Fallback;
    out = hexDigest(dig, 32);
    return DigestStatus::Ok;
}
#endif
}
#ifdef Q_OS_UNIX
QJsonObject descriptor(const QString& path, const struct stat& s, const QString& sha256) {
    return {{"path", path}, {"device", QString::number(qulonglong(s.st_dev))}, {"inode", QString::number(qulonglong(s.st_ino))},
            {"bytes", QString::number(s.st_size)}, {"sha256", sha256}};
}
#endif
bool libgcryptDigestReady() {
#ifdef Q_OS_UNIX
    return gcryptSha256() != nullptr;
#else
    return false;
#endif
}
QString digest(QFile& file, qint64 size, const std::function<bool()>& stop) {
    return digest(file, size, stop, DigestBackend::Auto);
}
QString digest(QFile& file, qint64 size, const std::function<bool()>& stop, DigestBackend backend) {
    if (size < 0 || !file.seek(0)) return {};
    const qint64 chunkSize = std::min<qint64>(1024 * 1024, size);
    QByteArray buffer(qsizetype(chunkSize), Qt::Uninitialized);
#ifdef Q_OS_UNIX
    if (backend == DigestBackend::Auto) {
        QString fastOut;
        const DigestStatus status = digestWithGcrypt(file, size, stop, buffer, chunkSize, fastOut);
        if (status == DigestStatus::Ok) return fastOut;
        if (status == DigestStatus::Failed) return {};
        if (!file.seek(0)) return {};
    }
#else
    Q_UNUSED(backend);
#endif
    QCryptographicHash hash(QCryptographicHash::Sha256);
    qint64 total = 0;
    while (total < size) {
        if (stop && stop()) return {};
        const qint64 want = std::min<qint64>(chunkSize, size - total);
        const qint64 got = file.read(buffer.data(), want);
        if (got <= 0) return {};
        hash.addData(QByteArrayView(buffer.constData(), qsizetype(got)));
        total += got;
    }
    return QString::fromLatin1(hash.result().toHex());
}
void captureStandardError(QProcess& process, bool& flooded, std::function<void(const QByteArray&)> sink) {
    auto bytes = std::make_shared<qint64>(0);
    QObject::connect(&process, &QProcess::readyReadStandardError, &process, [&process, &flooded, sink = std::move(sink), bytes] {
        process.setReadChannel(QProcess::StandardError);
        while (process.bytesAvailable() > 0) {
            const auto chunk = process.read(16384);
            *bytes += chunk.size();
            if (sink) sink(chunk);
            if (*bytes > 1024 * 1024) {
                flooded = true;
                break;
            }
        }
        process.setReadChannel(QProcess::StandardOutput);
    });
}
}
