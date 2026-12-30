#include "HelperFiles.h"
#include <QCryptographicHash>
#include <QScopeGuard>
#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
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

// Runtime-resolved SHA-256 from libgcrypt.so.20 (already mapped in putgd via libsecret-1 and
// libsystemd). Provides hardware SHA-NI / AVX2 / ARMv8 SHA2 acceleration in the resident without
// linking OpenSSL/libcrypto or maintaining custom cryptographic primitives. Falls back cleanly
// to QCryptographicHash::Sha256 if libgcrypt.so.20 is unavailable or fails its self-check.
struct GcryptSha256 {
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

GcryptSha256 initGcryptSha256() {
    GcryptSha256 api;
    void* handle = ::dlopen("libgcrypt.so.20", RTLD_LAZY | RTLD_NOLOAD);
    if (!handle) handle = ::dlopen("libgcrypt.so.20", RTLD_LAZY | RTLD_LOCAL);
    if (!handle) return api;
    auto closeOnFailure = qScopeGuard([&] { ::dlclose(handle); });

    const auto checkVersion = reinterpret_cast<GcryptSha256::CheckVersionFn>(::dlsym(handle, "gcry_check_version"));
    const auto mapName = reinterpret_cast<GcryptSha256::MapNameFn>(::dlsym(handle, "gcry_md_map_name"));
    const auto algoDlen = reinterpret_cast<GcryptSha256::AlgoDlenFn>(::dlsym(handle, "gcry_md_get_algo_dlen"));
    const auto mdOpen = reinterpret_cast<GcryptSha256::MdOpenFn>(::dlsym(handle, "gcry_md_open"));
    const auto mdWrite = reinterpret_cast<GcryptSha256::MdWriteFn>(::dlsym(handle, "gcry_md_write"));
    const auto mdRead = reinterpret_cast<GcryptSha256::MdReadFn>(::dlsym(handle, "gcry_md_read"));
    const auto mdClose = reinterpret_cast<GcryptSha256::MdCloseFn>(::dlsym(handle, "gcry_md_close"));
    if (!checkVersion || !mapName || !algoDlen || !mdOpen || !mdWrite || !mdRead || !mdClose) return api;

    // libgcrypt >= 1.6 is thread-safe by default using pthreads and initializes HW feature detection.
    if (!checkVersion("1.6.0")) return api;
    const int algo = mapName("SHA256");
    if (algo <= 0 || algoDlen(algo) != 32) return api;

    // One-time FIPS 180-4 self-check on "abc".
    GcryMdHd hd = nullptr;
    if (mdOpen(&hd, algo, 0) != 0 || !hd) return api;
    const auto closeHd = qScopeGuard([&] { mdClose(hd); });
    mdWrite(hd, "abc", 3);
    const unsigned char* dig = mdRead(hd, algo);
    static constexpr std::array<unsigned char, 32> kAbcSha256 = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
    };
    if (!dig || std::memcmp(dig, kAbcSha256.data(), kAbcSha256.size()) != 0) return api;

    closeOnFailure.dismiss();
    api.handle = handle;
    api.mdOpen = mdOpen;
    api.mdWrite = mdWrite;
    api.mdRead = mdRead;
    api.mdClose = mdClose;
    api.algo = algo;
    return api;
}

const GcryptSha256& gcryptSha256() {
    static const GcryptSha256 api = initGcryptSha256();
    return api;
}

enum class DigestStatus { Ok, Failed, Fallback };

DigestStatus digestWithGcrypt(QFile& file, qint64 size, const std::function<bool()>& stop,
                              QByteArray& buffer, qint64 chunkSize, QString& out) {
    const auto& api = gcryptSha256();
    if (!api.ready()) return DigestStatus::Fallback;
    GcryMdHd hd = nullptr;
    if (api.mdOpen(&hd, api.algo, 0) != 0 || !hd) return DigestStatus::Fallback;
    const auto closeHd = qScopeGuard([&] { api.mdClose(hd); });
    qint64 total = 0;
    while (total < size) {
        if (stop && stop()) return DigestStatus::Failed;
        const qint64 want = std::min<qint64>(chunkSize, size - total);
        const qint64 got = file.read(buffer.data(), want);
        if (got <= 0) return DigestStatus::Failed;
        api.mdWrite(hd, buffer.constData(), size_t(got));
        total += got;
    }
    const unsigned char* dig = api.mdRead(hd, api.algo);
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
QString digest(QFile& file, qint64 size, const std::function<bool()>& stop) {
    if (size < 0 || !file.seek(0)) return {};
    const qint64 chunkSize = std::min<qint64>(1024 * 1024, size);
    QByteArray buffer(qsizetype(chunkSize), Qt::Uninitialized);
#ifdef Q_OS_UNIX
    QString fastOut;
    const DigestStatus status = digestWithGcrypt(file, size, stop, buffer, chunkSize, fastOut);
    if (status == DigestStatus::Ok) return fastOut;
    if (status == DigestStatus::Failed) return {};
    if (!file.seek(0)) return {};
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
