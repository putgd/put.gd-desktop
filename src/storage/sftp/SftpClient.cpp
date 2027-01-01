#include "SftpClient.h"
#include "SftpSsh.h"
#include <QElapsedTimer>
#include <cerrno>
#include <limits>
#include <poll.h>
#include <unistd.h>
#include "putgd/strings/storage.h"
namespace putgd::sftp {
namespace {
// No reply for this long means the connection is gone; ssh's own keepalive ends a dead one sooner.
constexpr int replyDeadlineMs = 120000;
// A kept connection is asked for a sign of life when the server's last reply is older than this, and
// given up when none comes in time. A big upload can hold an answer back for seconds on a slow line.
constexpr int askAfterMs = 1000, answerDeadlineMs = 10000;
// What one pump() reads at most before it parses: a server can't make put.gd buffer more.
constexpr qsizetype receiveBudget = 1024 * 1024;
// put.gd's own cap on one read or write request's data.
constexpr quint64 maximumChunk = 64 * 1024;
// A WRITE or READ packet's bytes besides its data: length, type, id, handle string, offset, length.
quint64 overhead(quint64 handleBytes) { return 4 + 1 + 4 + 4 + handleBytes + 8 + 4 + 64; }
Error cancelledError() { return {"cancelled", putgd::strings::storage::sftp::cancelled(), {}}; }
}
Error Client::lost() {
    broken_ = true;
    if (!protocolError_.isEmpty()) return {"sftp_protocol", protocolError_, {}};
    // ssh's own words stay out of the error: they can name hosts, users and paths.
    return {"sftp_connection_lost", putgd::strings::storage::sftp_client::the_connection_to_the_server(), {}};
}
bool Client::probeAlive() {
    if (broken_ || eof_ || ssh_.output() < 0) return false;
    if (pump(0)) return false;
    return !broken_ && !eof_;
}
bool Client::answers() {
    if (!probeAlive()) return false;
    if (heard_.isValid() && heard_.elapsed() < askAfterMs) return true;
    const auto id = nextId();
    wire::Reply reply;
    return !request(id, wire::path(wire::Realpath, id, "."), answerDeadlineMs) && !await(id, reply, answerDeadlineMs);
}
Error Client::pump(int milliseconds) {
    if (broken_) return lost();
    if (eof_) return {};
    pollfd fds[2]{{ssh_.output(), POLLIN, 0}, {ssh_.errors(), POLLIN, 0}};
    const int count = ::poll(fds, ssh_.errors() >= 0 ? 2 : 1, milliseconds);
    if (count < 0 && errno != EINTR) return lost();
    if (ssh_.errors() >= 0 && fds[1].revents) ssh_.drainErrors();
    if (!fds[0].revents) return {};
    char buffer[65536];
    qsizetype taken = 0;
    while (taken < receiveBudget) {
        const auto read = ::read(ssh_.output(), buffer, sizeof buffer);
        if (read > 0) {
            framer_.append(QByteArray(buffer, qsizetype(read)));
            taken += read;
            continue;
        }
        if (read < 0 && errno == EINTR) continue;
        if (read == 0) eof_ = true;  // the replies already read still count
        else if (errno != EAGAIN && errno != EWOULDBLOCK) eof_ = true;
        break;
    }
    QString error;
    while (auto packet = framer_.next(&error)) {
        auto reply = wire::parse(*packet, &error);
        if (!reply) { protocolError_ = error; return lost(); }
        // Each outstanding request is answered exactly once; nothing else may arrive.
        if (!outstanding_.erase(reply->id)) {
            protocolError_ = putgd::strings::storage::sftp_client::the_server_sent_an_unexpected();
            return lost();
        }
        heard_.start();
        if (abandoned_.erase(reply->id)) continue;  // a request given up on (a cancelled write)
        replies_[reply->id] = std::move(*reply);
    }
    if (!error.isEmpty()) { protocolError_ = error; return lost(); }
    return {};
}
Error Client::send(const QByteArray& packet, int deadlineMs) {
    qsizetype written = 0;
    QElapsedTimer waited, started;
    waited.start();
    started.start();
    while (written < packet.size()) {
        // A packet is sent whole: cutting one short would garble the stream for every later request.
        if (written == 0 && cancelled_ && cancelled_->load()) return cancelledError();
        if (eof_) return lost();
        const auto count = ::write(ssh_.input(), packet.constData() + written, size_t(packet.size() - written));
        if (count > 0) { written += count; waited.restart(); continue; }
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (waited.elapsed() > replyDeadlineMs || started.elapsed() > deadlineMs) return lost();
            // While ssh can't take more, read its replies and its stderr so it never waits on us.
            pollfd fds[3]{{ssh_.input(), POLLOUT, 0}, {ssh_.output(), POLLIN, 0}, {ssh_.errors(), POLLIN, 0}};
            ::poll(fds, ssh_.errors() >= 0 ? 3 : 2, 100);
            if (ssh_.errors() >= 0 && fds[2].revents) ssh_.drainErrors();
            if (fds[1].revents)
                if (auto e = pump(0)) return e;
            continue;
        }
        // EPIPE (ssh has exited; the worker ignores SIGPIPE) and any other write error: the connection is gone.
        return lost();
    }
    return {};
}
Error Client::request(quint32 id, const QByteArray& packet, int deadlineMs) {
    // Outstanding before the first byte goes: a reply can come back before send() returns.
    outstanding_.insert(id);
    if (auto e = send(packet, deadlineMs)) {
        if (e.code == QLatin1String("cancelled")) outstanding_.erase(id);  // nothing of it was sent
        return e;
    }
    return {};
}
Error Client::await(quint32 id, wire::Reply& reply, int deadlineMs, const AfterCancel* after) {
    QElapsedTimer waited, cancelled;
    waited.start();
    while (true) {
        if (const auto found = replies_.find(id); found != replies_.end()) {
            reply = std::move(found->second);
            replies_.erase(found);
            return {};
        }
        if (eof_) return lost();
        if (cancelled_ && cancelled_->load()) {
            abandoned_.insert(id);
            return cancelledError();
        }
        if (after && !cancelled.isValid() && after->cancelled.load()) cancelled.start();
        if (waited.elapsed() > deadlineMs || (cancelled.isValid() && cancelled.elapsed() > after->milliseconds)) { broken_ = true; return {"sftp_timeout", putgd::strings::storage::sftp_client::the_server_stopped_responding(), {}}; }
        if (auto e = pump(100)) return e;
    }
}
Error Client::handshake(bool& noise, QByteArray* home, Status* homeStatus) {
    noise = false;
    if (auto e = send(wire::init())) return e;
    QElapsedTimer waited;
    waited.start();
    while (true) {
        if (cancelled_ && cancelled_->load()) return cancelledError();
        if (waited.elapsed() > 60000) return lost();
        pollfd fds[2]{{ssh_.output(), POLLIN, 0}, {ssh_.errors(), POLLIN, 0}};
        ::poll(fds, ssh_.errors() >= 0 ? 2 : 1, 100);
        if (ssh_.errors() >= 0 && fds[1].revents) ssh_.drainErrors();
        if (!fds[0].revents) {
            if (!ssh_.running()) return lost();
            continue;
        }
        char buffer[65536];
        const auto read = ::read(ssh_.output(), buffer, sizeof buffer);
        if (read < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (read <= 0) return lost();
        framer_.append(QByteArray(buffer, qsizetype(read)));
        QString error;
        const auto packet = framer_.next(&error);
        if (!error.isEmpty()) { noise = true; protocolError_ = error; return lost(); }
        if (!packet) continue;
        const auto reply = wire::parse(*packet, &error);
        if (!reply || reply->type != wire::Version) { noise = true; protocolError_ = error.isEmpty() ? putgd::strings::storage::sftp_client::the_server_did_not_start() : error; return lost(); }
        if (reply->version != 3) { protocolError_ = putgd::strings::storage::sftp_client::the_server_answered_with_sftp(reply->version); return lost(); }
        extensions_ = reply->extensions;
        break;
    }
    const bool wantLimits = has("limits@openssh.com", "1");
    const bool wantHome = home != nullptr && homeStatus != nullptr;
    quint32 limitsId = 0, homeId = 0;
    if (wantLimits) {
        limitsId = nextId();
        if (auto e = request(limitsId, wire::extended(limitsId, "limits@openssh.com", {}))) return e;
    }
    if (wantHome) {
        homeId = nextId();
        if (auto e = request(homeId, wire::path(wire::Realpath, homeId, QByteArray(".")))) return e;
    }
    if (wantLimits) {
        wire::Reply reply;
        if (auto e = await(limitsId, reply)) return e;
        if (reply.type == wire::Status && reply.code == wire::Unsupported) {
            // Keep default chunk sizes when the server advertises limits@openssh.com but declines it.
        } else if (reply.type != wire::ExtendedReply) {
            protocolError_ = putgd::strings::storage::sftp_client::unexpected_limits_reply();
            return lost();
        } else {
            const auto l = wire::limits(reply.data);
            if (!l) { protocolError_ = putgd::strings::storage::sftp_client::the_server_sent_malformed_sftp(); return lost(); }
            // Zero means no limit of that kind; a packet limit bounds the data with the header around it.
            auto fit = [&](quint64 data) {
                auto chunk = data ? qMin(data, maximumChunk) : maximumChunk;
                if (l->packet) chunk = l->packet > overhead(256) ? qMin(chunk, l->packet - overhead(256)) : 0;
                return chunk;
            };
            writeChunk_ = fit(l->write);
            readChunk_ = fit(l->read);
            if (writeChunk_ < 512 || readChunk_ < 512) { protocolError_ = putgd::strings::storage::sftp_client::the_servers_sftp_packet_limits(); return lost(); }
        }
    }
    if (wantHome) {
        wire::Reply reply;
        if (auto e = await(homeId, reply)) return e;
        if (reply.type == wire::Status) {
            *homeStatus = {reply.code == wire::Ok ? quint32(wire::Failure) : reply.code, reply.message};
            home->clear();
        } else if (reply.type == wire::Name && reply.names.size() == 1) {
            *home = reply.names.first().name;
            *homeStatus = {};
        } else {
            protocolError_ = putgd::strings::storage::sftp_client::unexpected_path_reply();
            return lost();
        }
    }
    return {};
}
bool Client::has(const char* extension, const char* version) const {
    for (const auto& [name, data] : extensions_) if (name == extension && data == version) return true;
    return false;
}
Error Client::statusOnly(const wire::Reply& reply, Status& status) {
    if (reply.type != wire::Status) { protocolError_ = putgd::strings::storage::sftp_client::the_server_sent_an_unexpected(); return lost(); }
    status = {reply.code, reply.message};
    return {};
}
Error Client::simple(const QByteArray& packet, quint32 id, Status& status, int deadlineMs) {
    // One budget for the send and the reply: on a slow link the send alone can take long.
    QElapsedTimer budget;
    budget.start();
    if (auto e = request(id, packet, deadlineMs)) return e;
    wire::Reply reply;
    if (auto e = await(id, reply, int(qMax<qint64>(0, deadlineMs - budget.elapsed())))) return e;
    return statusOnly(reply, status);
}
Error Client::realpath(const QByteArray& path, QByteArray& absolute, Status& status) {
    const auto id = nextId();
    if (auto e = request(id, wire::path(wire::Realpath, id, path.isEmpty() ? QByteArray(".") : path))) return e;
    wire::Reply reply;
    if (auto e = await(id, reply)) return e;
    if (reply.type == wire::Status) { status = {reply.code == wire::Ok ? quint32(wire::Failure) : reply.code, reply.message}; return {}; }
    if (reply.type != wire::Name || reply.names.size() != 1) { protocolError_ = putgd::strings::storage::sftp_client::unexpected_path_reply(); return lost(); }
    absolute = reply.names.first().name;
    status = {};
    return {};
}
namespace {
}
Error Client::lstat(const QByteArray& path, wire::Attributes& attributes, Status& status, bool follow) {
    const auto id = nextId();
    if (auto e = request(id, wire::path(follow ? wire::Stat : wire::Lstat, id, path))) return e;
    wire::Reply reply;
    if (auto e = await(id, reply)) return e;
    if (reply.type == wire::Status) { status = {reply.code == wire::Ok ? quint32(wire::Failure) : reply.code, reply.message}; return {}; }
    if (reply.type != wire::Attrs) { protocolError_ = putgd::strings::storage::sftp_client::unexpected_stat_reply(); return lost(); }
    attributes = reply.attributes;
    status = {};
    return {};
}
Error Client::fstat(const QByteArray& handle, wire::Attributes& attributes, Status& status, const AfterCancel* after) {
    const auto id = nextId();
    if (auto e = request(id, wire::path(wire::Fstat, id, handle))) return e;
    wire::Reply reply;
    if (auto e = await(id, reply, replyDeadlineMs, after)) return e;
    if (reply.type == wire::Status) { status = {reply.code == wire::Ok ? quint32(wire::Failure) : reply.code, reply.message}; return {}; }
    if (reply.type != wire::Attrs) { protocolError_ = putgd::strings::storage::sftp_client::unexpected_stat_reply(); return lost(); }
    attributes = reply.attributes;
    status = {};
    return {};
}
Error Client::openExclusive(const QByteArray& path, QByteArray& handle, Status& status, const AfterCancel* after) {
    const auto id = nextId();
    if (auto e = request(id, wire::open(id, path, wire::OpenWrite | wire::OpenCreate | wire::OpenExclusive))) return e;
    wire::Reply reply;
    if (auto e = await(id, reply, replyDeadlineMs, after)) return e;
    if (reply.type == wire::Status) { status = {reply.code == wire::Ok ? quint32(wire::Failure) : reply.code, reply.message}; return {}; }
    if (reply.type != wire::Handle) { protocolError_ = putgd::strings::storage::sftp_client::unexpected_open_reply(); return lost(); }
    handle = reply.handle;
    status = {};
    return {};
}
Error Client::openRead(const QByteArray& path, QByteArray& handle, Status& status) {
    const auto id = nextId();
    if (auto e = request(id, wire::open(id, path, wire::OpenRead))) return e;
    wire::Reply reply;
    if (auto e = await(id, reply)) return e;
    if (reply.type == wire::Status) { status = {reply.code == wire::Ok ? quint32(wire::Failure) : reply.code, reply.message}; return {}; }
    if (reply.type != wire::Handle) { protocolError_ = putgd::strings::storage::sftp_client::unexpected_open_reply(); return lost(); }
    handle = reply.handle;
    status = {};
    return {};
}
Error Client::write(const QByteArray& handle, QIODevice& source, qint64 total, QCryptographicHash& hash, const std::function<void(qint64)>& sent, Status& status) {
    constexpr int window = 64;
    std::map<quint32, qint64> inFlight;  // request id → bytes
    qint64 offset = 0, acknowledged = 0;
    QByteArray chunk;
    status = {};
    const auto give = [&] {  // requests not answered yet are given up on: their replies are dropped
        for (const auto& [id, bytes] : inFlight) abandoned_.insert(id);
    };
    QElapsedTimer progress;  // since the last acknowledgement
    progress.start();
    while (acknowledged < total || !inFlight.empty()) {
        if (cancelled_ && cancelled_->load()) { give(); return cancelledError(); }
        while (offset < total && int(inFlight.size()) < window && status.code == wire::Ok) {
            chunk.resize(qsizetype(qMin<qint64>(qint64(writeChunk_), total - offset)));
            const auto read = source.read(chunk.data(), chunk.size());
            if (read != chunk.size()) { give(); return {"artifact_changed", putgd::strings::storage::sftp_client::the_file_changed_could_not(), {}}; }
            hash.addData(QByteArrayView(chunk.constData(), read));
            const auto id = nextId();
            if (auto e = request(id, wire::write(id, handle, quint64(offset), chunk.constData(), quint32(read)))) { give(); return e; }
            inFlight[id] = read;
            offset += read;
        }
        if (inFlight.empty()) break;
        if (auto e = pump(replies_.empty() ? 100 : 0)) return e;
        bool answered = false;
        for (auto it = inFlight.begin(); it != inFlight.end();) {
            const auto found = replies_.find(it->first);
            if (found == replies_.end()) { ++it; continue; }
            const auto reply = std::move(found->second);
            replies_.erase(found);
            if (reply.type != wire::Status) { protocolError_ = putgd::strings::storage::sftp_client::unexpected_write_reply(); return lost(); }
            if (reply.code != wire::Ok && status.code == wire::Ok) status = {reply.code, reply.message};
            // Only bytes the server confirmed count as sent.
            if (reply.code == wire::Ok) acknowledged += it->second;
            answered = true;
            it = inFlight.erase(it);
        }
        if (answered) progress.restart();
        else if (eof_) { give(); return lost(); }
        else if (progress.elapsed() > replyDeadlineMs) { give(); broken_ = true; return {"sftp_timeout", putgd::strings::storage::sftp_client::the_server_stopped_acknowledging_the(), {}}; }
        if (status.code != wire::Ok && inFlight.empty()) return {};
        if (sent && answered) sent(acknowledged);
    }
    return {};
}
Error Client::readHash(const QByteArray& handle, qint64 bound, QCryptographicHash& hash, qint64& size, Status& status) {
    size = 0;
    status = {};
    if (bound < 0) return {};
    constexpr int window = 16;
    const quint64 maxOffset = quint64(bound);
    const quint64 windowBytes = quint64(window) * readChunk_;
    struct Pending { quint64 offset; quint32 length; };
    std::map<quint32, Pending> inFlight;  // request id → requested range
    std::map<quint64, quint32> gaps;      // short-read tails waiting to be re-requested
    std::map<quint64, QByteArray> ready;  // out-of-order bytes waiting for hashOffset
    quint64 hashOffset = 0, nextOffset = 0;
    std::optional<quint64> eofOffset, errorOffset;
    Status firstError;
    const auto stopOffset = [&] {
        constexpr auto none = std::numeric_limits<quint64>::max();
        return qMin(eofOffset.value_or(none), errorOffset.value_or(none));
    };
    const auto done = [&] { return size > bound || hashOffset >= stopOffset(); };
    const auto give = [&] {
        for (const auto& entry : inFlight)
            if (replies_.erase(entry.first) == 0 && outstanding_.count(entry.first)) abandoned_.insert(entry.first);
    };
    const auto drainReady = [&] {
        const quint64 stop = stopOffset();
        while (size <= bound && hashOffset < stop && !ready.empty() && ready.begin()->first == hashOffset) {
            auto it = ready.begin();
            hash.addData(it->second);
            size += it->second.size();
            hashOffset += quint64(it->second.size());
            ready.erase(it);
        }
    };
    QElapsedTimer progress;
    progress.start();
    while (!done() || !inFlight.empty()) {
        if (cancelled_ && cancelled_->load()) { give(); return cancelledError(); }
        if (!done()) {
            const quint64 stop = stopOffset();
            while (!gaps.empty() && int(inFlight.size()) < window) {
                auto it = gaps.begin();
                const quint64 off = it->first;
                quint32 len = it->second;
                gaps.erase(it);
                if (off >= stop || off > maxOffset) { gaps.clear(); break; }
                if (quint64(len) > stop - off) len = quint32(stop - off);
                const auto id = nextId();
                if (auto e = request(id, wire::read(id, handle, off, len))) { give(); return e; }
                inFlight[id] = {off, len};
            }
            while (gaps.empty() && int(inFlight.size()) < window && nextOffset <= maxOffset && nextOffset < stop &&
                   nextOffset - hashOffset + readChunk_ <= windowBytes) {
                const auto len = quint32(qMin<quint64>(readChunk_, stop - nextOffset));
                const auto id = nextId();
                if (auto e = request(id, wire::read(id, handle, nextOffset, len))) { give(); return e; }
                inFlight[id] = {nextOffset, len};
                nextOffset += len;
            }
        }
        if (inFlight.empty()) break;
        bool queued = false;
        for (const auto& entry : inFlight)
            if (replies_.count(entry.first)) { queued = true; break; }
        if (auto e = pump(queued ? 0 : 100)) { give(); return e; }
        bool answered = false;
        for (auto it = inFlight.begin(); it != inFlight.end();) {
            const auto found = replies_.find(it->first);
            if (found == replies_.end()) { ++it; continue; }
            auto reply = std::move(found->second);
            replies_.erase(found);
            const auto req = it->second;
            it = inFlight.erase(it);
            answered = true;
            if (reply.type == wire::Status) {
                if (reply.code == wire::Eof) {
                    if (!eofOffset || req.offset < *eofOffset) eofOffset = req.offset;
                } else if (!errorOffset || req.offset < *errorOffset) {
                    errorOffset = req.offset;
                    firstError = {reply.code, reply.message};
                }
                continue;
            }
            if (reply.type != wire::Data || reply.data.isEmpty() || quint64(reply.data.size()) > req.length) {
                protocolError_ = putgd::strings::storage::sftp_client::unexpected_read_reply();
                give();
                return lost();
            }
            const auto got = quint64(reply.data.size());
            if (size <= bound && req.offset < stopOffset()) {
                if (req.offset == hashOffset) {
                    hash.addData(reply.data);
                    size += reply.data.size();
                    hashOffset += got;
                    drainReady();
                } else if (req.offset > hashOffset) {
                    auto next = ready.lower_bound(req.offset);
                    if (next != ready.begin()) {
                        auto prev = std::prev(next);
                        if (prev->first + quint64(prev->second.size()) == req.offset) prev->second.append(reply.data);
                        else ready.emplace_hint(next, req.offset, std::move(reply.data));
                    } else {
                        ready.emplace_hint(next, req.offset, std::move(reply.data));
                    }
                }
                if (got < req.length) {
                    const quint64 gapOffset = req.offset + got;
                    if (gapOffset <= maxOffset && gapOffset < stopOffset()) gaps[gapOffset] = quint32(req.length - got);
                }
            }
        }
        if (answered) progress.restart();
        else if (eof_) { give(); return lost(); }
        else if (progress.elapsed() > replyDeadlineMs) {
            give();
            broken_ = true;
            return {"sftp_timeout", putgd::strings::storage::sftp_client::the_server_stopped_responding(), {}};
        }
    }
    if (size <= bound && errorOffset && (!eofOffset || *errorOffset < *eofOffset)) status = firstError;
    return {};
}
Error Client::fsync(const QByteArray& handle, Status& status) {
    const auto id = nextId();
    return simple(wire::extended(id, "fsync@openssh.com", wire::string(handle)), id, status);
}
Error Client::close(const QByteArray& handle, Status& status, int deadlineMs) {
    const auto id = nextId();
    return simple(wire::close(id, handle), id, status, deadlineMs);
}
Error Client::remove(const QByteArray& path, Status& status, int deadlineMs) {
    const auto id = nextId();
    return simple(wire::path(wire::Remove, id, path), id, status, deadlineMs);
}
Error Client::mkdir(const QByteArray& path, Status& status) {
    const auto id = nextId();
    return simple(wire::mkdir(id, path), id, status);
}
std::optional<wire::FileSystem> Client::statvfs(const QByteArray& path) {
    if (!has("statvfs@openssh.com", "2")) return std::nullopt;
    const auto id = nextId();
    if (request(id, wire::extended(id, "statvfs@openssh.com", wire::string(path)))) return std::nullopt;
    wire::Reply reply;
    if (await(id, reply) || reply.type != wire::ExtendedReply) return std::nullopt;
    return wire::fileSystem(reply.data);
}
}
