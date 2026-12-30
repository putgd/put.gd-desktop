#pragma once
#include <QByteArray>
#include <QByteArrayView>
#include <cstddef>
#include <cstdint>
namespace putgd {
// FIPS 180-4 SHA-256 with runtime x86-64 SHA-NI acceleration and an unrolled portable
// fallback. Zero OpenSSL/libcrypto dependency so the resident never maps libcrypto.
class FastSha256 final {
public:
    enum class Backend { Auto, Scalar, ShaNi };
    FastSha256();
    explicit FastSha256(Backend backend);
    static bool hasShaNi() noexcept;
    void reset() noexcept;
    void update(const void* data, size_t size) noexcept;
    void update(QByteArrayView data) noexcept { update(data.data(), size_t(data.size())); }
    QByteArray finish();
    QByteArray finishHex();
    static QByteArray hash(QByteArrayView data);
    static QByteArray hashHex(QByteArrayView data);
private:
    void compress(const uint8_t* blocks, size_t blockCount) noexcept;
    uint32_t state_[8]{};
    uint8_t buffer_[64]{};
    uint64_t totalBytes_ = 0;
    size_t buffered_ = 0;
    bool useShaNi_ = false;
};
}
