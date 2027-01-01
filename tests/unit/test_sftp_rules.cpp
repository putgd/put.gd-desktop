#include "storage/sftp/SftpClient.h"
#include "storage/sftp/SftpCommon.h"
#include "storage/sftp/SftpSsh.h"
#include "storage/sftp/SftpWire.h"
#include <QCryptographicHash>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>
#include <QtEndian>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <poll.h>
#include <thread>
#include <unistd.h>
#include <vector>
using namespace putgd;
namespace {
QByteArray be32(quint32 v) { QByteArray out(4, '\0'); qToBigEndian(v, out.data()); return out; }
QByteArray be64(quint64 v) { QByteArray out(8, '\0'); qToBigEndian(v, out.data()); return out; }
QByteArray sftpStr(const QByteArray& s) { return be32(quint32(s.size())) + s; }
QByteArray sftpPacket(quint8 type, const QByteArray& body) { return be32(quint32(body.size() + 1)) + char(type) + body; }
QByteArray sftpStatus(quint32 id, quint32 code, const QByteArray& msg = {}) {
    return sftpPacket(sftp::wire::Status, be32(id) + be32(code) + sftpStr(msg) + sftpStr({}));
}
QByteArray sftpData(quint32 id, const QByteArray& data) {
    return sftpPacket(sftp::wire::Data, be32(id) + sftpStr(data));
}
QByteArray sftpAttrs(quint32 id, quint64 size) {
    return sftpPacket(sftp::wire::Attrs, be32(id) + be32(0x1) + be64(size));
}
QByteArray sftpLimitsReply(quint32 id, quint64 packetMax, quint64 readMax, quint64 writeMax, quint64 handlesMax) {
    return sftpPacket(sftp::wire::ExtendedReply, be32(id) + be64(packetMax) + be64(readMax) + be64(writeMax) + be64(handlesMax));
}
QByteArray syntheticPayload(qsizetype length) {
    QByteArray out(length, Qt::Uninitialized);
    quint32 state = 0x9e3779b9u;
    for (qsizetype i = 0; i < length; ++i) {
        state = state * 1664525u + 1013904223u;
        out[i] = char((state >> 16) & 0xffu);
    }
    return out;
}
bool readExact(int fd, char* dst, size_t n) {
    size_t got = 0;
    while (got < n) {
        const auto r = ::read(fd, dst + got, n - got);
        if (r > 0) { got += size_t(r); continue; }
        if (r < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}
bool writeAll(int fd, const QByteArray& bytes) {
    size_t sent = 0;
    while (sent < size_t(bytes.size())) {
        const auto w = ::write(fd, bytes.constData() + sent, size_t(bytes.size()) - sent);
        if (w > 0) { sent += size_t(w); continue; }
        if (w < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}
bool hasInput(int fd, int timeoutMs) {
    pollfd pfd{fd, POLLIN, 0};
    int r = 0;
    do { r = ::poll(&pfd, 1, timeoutMs); } while (r < 0 && errno == EINTR);
    return r > 0 && (pfd.revents & POLLIN);
}
struct ServerRequest {
    quint8 type = 0;
    quint32 id = 0;
    quint64 offset = 0;
    quint32 length = 0;
    QByteArray name;
};
bool readRequest(int fd, ServerRequest& out) {
    char lenBuf[4];
    if (!readExact(fd, lenBuf, 4)) return false;
    const quint32 len = qFromBigEndian<quint32>(lenBuf);
    if (len < 1 || len > sftp::wire::maximumPacket) return false;
    QByteArray body(qsizetype(len), Qt::Uninitialized);
    if (!readExact(fd, body.data(), size_t(len))) return false;
    out = {};
    out.type = quint8(body[0]);
    if (out.type == sftp::wire::Init) return true;
    if (body.size() < 5) return false;
    out.id = qFromBigEndian<quint32>(body.constData() + 1);
    if (out.type == sftp::wire::Read) {
        if (body.size() < 9) return false;
        const quint32 hLen = qFromBigEndian<quint32>(body.constData() + 5);
        const qsizetype pos = 9 + qsizetype(hLen);
        if (body.size() < pos + 12) return false;
        out.offset = qFromBigEndian<quint64>(body.constData() + pos);
        out.length = qFromBigEndian<quint32>(body.constData() + pos + 8);
    } else if (out.type == sftp::wire::Extended) {
        if (body.size() < 9) return false;
        const quint32 nLen = qFromBigEndian<quint32>(body.constData() + 5);
        if (body.size() < 9 + qsizetype(nLen)) return false;
        out.name = body.mid(9, qsizetype(nLen));
    }
    return true;
}
bool replyControl(int writeFd, const ServerRequest& req, quint64 statSize, quint64 limitsRead = 65536) {
    if (req.type == sftp::wire::Init) return true;
    if (req.type == sftp::wire::Extended && req.name == "limits@openssh.com")
        return writeAll(writeFd, sftpLimitsReply(req.id, 262144, limitsRead, 65536, 64));
    if (req.type == sftp::wire::Close) return writeAll(writeFd, sftpStatus(req.id, sftp::wire::Ok));
    if (req.type == sftp::wire::Lstat || req.type == sftp::wire::Stat) return writeAll(writeFd, sftpAttrs(req.id, statSize));
    return writeAll(writeFd, sftpStatus(req.id, sftp::wire::Unsupported));
}
QByteArray sliceReply(quint32 id, const QByteArray& file, quint64 offset, quint32 length, quint32 maxReply = 0) {
    if (offset >= quint64(file.size())) return sftpStatus(id, sftp::wire::Eof);
    quint64 avail = quint64(file.size()) - offset;
    quint64 take = qMin<quint64>(length, avail);
    if (maxReply > 0) take = qMin<quint64>(take, maxReply);
    return sftpData(id, file.mid(qsizetype(offset), qsizetype(take)));
}
struct MockSftpSession {
    sftp::SshProcess ssh;
    std::thread server;
    bool ok = false;
    MockSftpSession(std::function<void(int, int)> fn, const QByteArray& prefill = {}) {
        static const auto ignored = std::signal(SIGPIPE, SIG_IGN);
        (void)ignored;
        int c2s[2]{-1, -1}, s2c[2]{-1, -1};
        if (::pipe2(c2s, O_CLOEXEC) != 0) return;
        if (::pipe2(s2c, O_CLOEXEC) != 0) { ::close(c2s[0]); ::close(c2s[1]); return; }
        if (!prefill.isEmpty() && !writeAll(s2c[1], prefill)) {
            ::close(c2s[0]); ::close(c2s[1]); ::close(s2c[0]); ::close(s2c[1]);
            return;
        }
        ssh.adoptPipes(c2s[1], s2c[0]);
        ok = true;
        server = std::thread([r = c2s[0], w = s2c[1], fn = std::move(fn)] {
            fn(r, w);
            ::close(r);
            ::close(w);
        });
    }
    void finish() {
        ssh.kill();
        if (server.joinable()) server.join();
    }
    ~MockSftpSession() { finish(); }
};
}
// SFTP destination (#1871). The Server field decides which machine ssh signs in to and the
// folder decides where files land; a paste read wrongly would send files, and the user's
// key, somewhere else without an error. The reply parser reads bytes from a server.
class SftpRulesTest : public QObject {
    Q_OBJECT
    static QJsonObject settings(const QString& server, const QString& folder = {}) {
        auto value = sftp::defaults();
        value["server"] = server;
        value["folder"] = folder;
        return value;
    }
    static QByteArray packet(quint8 type, const QByteArray& body) {
        QByteArray out(4, '\0');
        qToBigEndian(quint32(body.size() + 1), out.data());
        return out + char(type) + body;
    }
    static QByteArray u32(quint32 v) { QByteArray out(4, '\0'); qToBigEndian(v, out.data()); return out; }
private slots:
    void pastedAddressesFillTheirFields() {
        struct Case { const char* text; const char* host; int port; const char* user; const char* folder; };
        for (const auto& c : std::initializer_list<Case>{
                 {"files.example.com", "files.example.com", 0, "", ""},
                 {"files.example.com:2222", "files.example.com", 2222, "", ""},
                 {"alice@files.example.com:2222", "files.example.com", 2222, "alice", ""},
                 {"[2001:db8::7]:2200", "2001:db8::7", 2200, "", ""},
                 {"2001:db8::7", "2001:db8::7", 0, "", ""},
                 {"shots", "shots", 0, "", ""},
                 {"sftp://alice@files.example.com:2222/srv/www/shots", "files.example.com", 2222, "alice", "/srv/www/shots"},
                 {"sftp://files.example.com/~/shots", "files.example.com", 0, "", "~/shots"},
                 {"sftp://al%69ce@files.example.com/a%20b", "files.example.com", 0, "alice", "/a b"},
                 {"alice@files.example.com:/srv/shots", "files.example.com", 0, "alice", "/srv/shots"},
                 {"alice@files.example.com:shots", "files.example.com", 0, "alice", "shots"},
                 {"sftp://files.example.com:2222/", "files.example.com", 2222, "", "/"},
                 {"  files.example.com  ", "files.example.com", 0, "", ""}}) {
            QString why;
            const auto address = sftp::parseServer(c.text, &why);
            QVERIFY2(address, c.text);
            QCOMPARE(address->host, QString(c.host));
            QCOMPARE(address->port, c.port);
            QCOMPARE(address->user, QString(c.user));
            QCOMPARE(address->folder, QString(c.folder));
        }
        QCOMPARE(sftp::serverText("2001:db8::7", 2200), QString("[2001:db8::7]:2200"));
        QCOMPARE(sftp::serverText("files.example.com", 0), QString("files.example.com"));
    }
    void addressesThatAreNotOneAreRefused() {
        for (const auto* text : {"sftp://alice:secret@files.example.com/x", "alice:secret@files.example.com", "-oProxyCommand=x", "files.example.com:0",
                                 "files.example.com:70000", "files.example.com:123456", "files .example.com", "[files.example.com]:22", "[2001:db8::7", "files.example.com:", "sftp://h/x?y"}) {
            QString why;
            QVERIFY2(!sftp::parseServer(text, &why), text);
            QVERIFY(!why.isEmpty());
        }
        // A password is refused in words that say where it goes instead.
        QString why;
        sftp::parseServer("sftp://alice:secret@h/x", &why);
        QVERIFY(!why.contains("secret"));
    }
    void savedSettingsHoldOnlyTheHostAndPort() {
        QVERIFY(sftp::validate(settings("files.example.com:2222", "~/shots")).code.isEmpty());
        // A draft without a server saves; it can't be used yet.
        QVERIFY(sftp::validate(settings("")).code.isEmpty());
        QCOMPARE(sftp::validate(settings(""), true).details["field"].toString(), QString("server"));
        QCOMPARE(sftp::validate(settings("alice@files.example.com")).details["field"].toString(), QString("server"));
        QCOMPARE(sftp::validate(settings("h", "~bob/x")).details["field"].toString(), QString("folder"));
        auto link = settings("h");
        link["publicUrlBase"] = "http://files.example.com/shots/";
        QCOMPARE(sftp::validate(link).details["field"].toString(), QString("publicUrlBase"));
        link["publicUrlBase"] = "https://u:p@files.example.com/";
        QCOMPARE(sftp::validate(link).details["field"].toString(), QString("publicUrlBase"));
        auto extra = settings("h");
        extra["port"] = 22;
        QVERIFY(!sftp::validate(extra).code.isEmpty());
    }
    void foldersAndLinksAreWhereTheFileIs() {
        QCOMPARE(sftp::remoteFolder("~"), QString());
        QCOMPARE(sftp::remoteFolder("~/shots/"), QString("shots"));
        QCOMPARE(sftp::remoteFolder("/srv/shots//"), QString("/srv/shots"));
        QCOMPARE(sftp::remoteFolder("/"), QString("/"));
        auto s = settings("[2001:db8::7]:2200");
        QCOMPARE(sftp::linkFor(s, "a b.png"), QString());
        s["publicUrlBase"] = "https://files.example.com/shots";
        QCOMPARE(sftp::linkFor(s, "a b#?.png"), QString("https://files.example.com/shots/a%20b%23%3F.png"));
        QCOMPARE(sftp::location(s, "/srv/shots/a.png"), QString("[2001:db8::7]:/srv/shots/a.png"));
    }
    void remoteFolderCacheSafetyHandlesLexicalEdgeCases() {
        // Root, trailing slashes, redundant slashes, and '.' segments normalize cleanly.
        QCOMPARE(sftp::normalizeRemoteFolderForCache("/"), QString("/"));
        QCOMPARE(sftp::normalizeRemoteFolderForCache("//"), QString("/"));
        QCOMPARE(sftp::normalizeRemoteFolderForCache("///"), QString("/"));
        QCOMPARE(sftp::normalizeRemoteFolderForCache("/."), QString("/"));
        QCOMPARE(sftp::normalizeRemoteFolderForCache("/./."), QString("/"));
        QCOMPARE(sftp::normalizeRemoteFolderForCache("/srv/shots"), QString("/srv/shots"));
        QCOMPARE(sftp::normalizeRemoteFolderForCache("/srv/shots/"), QString("/srv/shots"));
        QCOMPARE(sftp::normalizeRemoteFolderForCache("/srv/shots///"), QString("/srv/shots"));
        QCOMPARE(sftp::normalizeRemoteFolderForCache("//srv//shots//sub/"), QString("/srv/shots/sub"));
        QCOMPARE(sftp::normalizeRemoteFolderForCache("/a/./b"), QString("/a/b"));
        QCOMPARE(sftp::normalizeRemoteFolderForCache("/a/./b/."), QString("/a/b"));
        // Dot-prefixed or dot-containing names are ordinary directory names, not '.' or '..'.
        QCOMPARE(sftp::normalizeRemoteFolderForCache("/srv/.shots/..archive/v1..2"), QString("/srv/.shots/..archive/v1..2"));
        // Any '..' segment or non-absolute path is refused for caching.
        QCOMPARE(sftp::normalizeRemoteFolderForCache("/a/../b"), QString());
        QCOMPARE(sftp::normalizeRemoteFolderForCache("/a/link/../real"), QString());
        QCOMPARE(sftp::normalizeRemoteFolderForCache("/.."), QString());
        QCOMPARE(sftp::normalizeRemoteFolderForCache("/a/b/.."), QString());
        QCOMPARE(sftp::normalizeRemoteFolderForCache(""), QString());
        QCOMPARE(sftp::normalizeRemoteFolderForCache("."), QString());
        QCOMPARE(sftp::normalizeRemoteFolderForCache("uploads"), QString());
        QCOMPARE(sftp::normalizeRemoteFolderForCache("./uploads"), QString());
        QCOMPARE(sftp::normalizeRemoteFolderForCache("../uploads"), QString());

        // Direct non-symlink matches are cacheable.
        QVERIFY(sftp::canCacheRemoteFolder("/srv/shots", "/srv/shots"));
        QVERIFY(sftp::canCacheRemoteFolder("/srv/shots/", "/srv/shots"));
        QVERIFY(sftp::canCacheRemoteFolder("/srv//shots///", "/srv/shots"));
        QVERIFY(sftp::canCacheRemoteFolder("/a/./b/.", "/a/b"));
        QVERIFY(sftp::canCacheRemoteFolder("/", "/"));
        QVERIFY(sftp::canCacheRemoteFolder("///", "/"));
        QVERIFY(sftp::canCacheRemoteFolder("/.", "/"));
        QVERIFY(sftp::canCacheRemoteFolder("/home/synth/uploads", "/home/synth/uploads"));
        QVERIFY(sftp::canCacheRemoteFolder("/home/synth/./uploads", "/home/synth/uploads"));

        // Symlinked folders (leaf or parent), '..' traversals, relative inputs, and empty/unnormalized
        // canonical paths are never cacheable.
        QVERIFY(!sftp::canCacheRemoteFolder("/srv/link", "/srv/dirA"));
        QVERIFY(!sftp::canCacheRemoteFolder("/srv/link/", "/srv/dirA"));
        QVERIFY(!sftp::canCacheRemoteFolder("/srv/linkParent/sub", "/srv/realParentA/sub"));
        QVERIFY(!sftp::canCacheRemoteFolder("/home/synth/uploads", "/mnt/volA/uploads"));
        QVERIFY(!sftp::canCacheRemoteFolder("/a/../b", "/b"));
        QVERIFY(!sftp::canCacheRemoteFolder("/a/link/../real", "/a/real"));
        QVERIFY(!sftp::canCacheRemoteFolder("/..", "/"));
        QVERIFY(!sftp::canCacheRemoteFolder("uploads", "/home/synth/uploads"));
        QVERIFY(!sftp::canCacheRemoteFolder("./uploads", "/home/synth/uploads"));
        QVERIFY(!sftp::canCacheRemoteFolder("", "/home/synth"));
        QVERIFY(!sftp::canCacheRemoteFolder("/srv/shots", ""));
        QVERIFY(!sftp::canCacheRemoteFolder("/srv/shots", "/srv/shots/"));
    }
    void aPassphraseIsNeverAPasswordAndBothAreOptional() {
        const QJsonObject profile{{"provider", "sftp"}};
        QStringList names;
        QVERIFY(sftp::namedCredentials(profile, {}, &names).code.isEmpty());
        QCOMPARE(names, QStringList({"password", "passphrase"}));
        QVERIFY(sftp::namedCredentials(profile, {{"password", "x"}}, nullptr).code.isEmpty());
        // An empty value clears that one secret.
        QVERIFY(sftp::namedCredentials(profile, {{"passphrase", ""}}, nullptr).code.isEmpty());
        QCOMPARE(sftp::namedCredentials(profile, {{"password", "a\nb"}}, nullptr).code, QString("credential_invalid"));
        QCOMPARE(sftp::namedCredentials(profile, {{"token", "x"}}, nullptr).code, QString("credential_invalid"));
    }
    // The password answers only ssh's own prompt for this target, the passphrase only its prompt
    // for a configured key: a jump host's prompt or a server's keyboard-interactive text gets nothing.
    void askpassAnswersOnlyExactLocalPrompts() {
        using sftp::PromptKind;
        const QStringList hosts{"files.example.com"}, keys{"/home/alice/.ssh/id_ed25519"};
        const auto kind = [&](const QString& askpass, const QByteArray& prompt) { return sftp::matchPrompt(askpass, prompt, "alice", hosts, keys).kind; };
        QCOMPARE(kind({}, "alice@files.example.com's password: "), PromptKind::Password);
        QCOMPARE(kind({}, "Enter passphrase for key '/home/alice/.ssh/id_ed25519': "), PromptKind::Passphrase);
        QCOMPARE(sftp::matchPrompt({}, "Enter passphrase for key '/home/alice/.ssh/id_ed25519': ", "alice", hosts, keys).keyFile, keys.first());
        for (const auto* other : {"alice@jump.example.com's password: ", "bob@files.example.com's password: ", "Password: ", "(alice@files.example.com) Password: ",
                                  "alice@files.example.com's password:", " alice@files.example.com's password: ", "Enter passphrase for key '/home/alice/.ssh/id_ed25519':",
                                  "Enter passphrase for key '/home/alice/.ssh/other': ", "Verification code: ", "Enter passphrase: "})
            QCOMPARE(kind({}, other), PromptKind::Other);
        QCOMPARE(kind("confirm", "alice@files.example.com's password: "), PromptKind::Other);
        // ssh prints a key path cut to 100 bytes; two keys sharing those bytes can't be told apart.
        const QString longKey = "/home/alice/" + QString(100, 'k') + "/id_ed25519", otherLong = "/home/alice/" + QString(100, 'k') + "/id_rsa";
        const auto cut = "Enter passphrase for key '" + longKey.toUtf8().left(100) + "': ";
        QCOMPARE(sftp::matchPrompt({}, cut, "alice", hosts, {longKey}).kind, PromptKind::Passphrase);
        QCOMPARE(sftp::matchPrompt({}, cut, "alice", hosts, {longKey, otherLong}).kind, PromptKind::Ambiguous);
        QCOMPARE(sftp::matchPrompt({}, "Enter passphrase for key '" + longKey.toUtf8() + "': ", "alice", hosts, {longKey}).kind, PromptKind::Other);
        QCOMPARE(kind("none", "Confirm user presence for key ED25519-SK SHA256:x"), PromptKind::Touch);
        QCOMPARE(sftp::hostToken("files.example.com", 2222, {}), QString("[files.example.com]:2222"));
        QCOMPARE(sftp::hostToken("files.example.com", 22, "shots"), QString("shots"));
        QVERIFY(sftp::literalHostToken("[files.example.com]:2222"));
        for (const auto* pattern : {"*.example.com", "a,b", "!a", "|1|abc", ""}) QVERIFY2(!sftp::literalHostToken(pattern), pattern);
    }
    // #1892: the SSH key file is passed to ssh on its own, as one argument, and ssh then offers that
    // key rather than every agent key first; without one, nothing changes.
    void aChosenKeyIsPassedToSshAlone() {
        auto s = settings("files.example.com:2222");
        s["user"] = "alice";
        QVERIFY(sftp::validate(s).code.isEmpty());  // a destination saved without keyFile
        QVERIFY(sftp::identityArguments(s).isEmpty());
        QVERIFY(!sftp::connectionArguments(s, "none").contains("-i"));
        s["keyFile"] = QJsonValue::Null;
        QVERIFY(sftp::validate(s).code.isEmpty());
        s["keyFile"] = "/home/alice/keys/deploy key";
        QVERIFY(sftp::validate(s).code.isEmpty());
        const auto args = sftp::connectionArguments(s, "none");
        const auto i = args.indexOf("-i");
        QVERIFY(i >= 0);
        QCOMPARE(args[i + 1], QString("/home/alice/keys/deploy key"));
        QCOMPARE(args.mid(i + 2, 2), QStringList({"-o", "IdentitiesOnly=yes"}));
        // Before the subsystem and the destination, so ssh reads it as an option.
        QVERIFY(i < args.indexOf("-s") && i < args.indexOf("--"));
        for (const auto* refused : {"keys/id_ed25519", "", "/home/alice/%h_key", "/home/${USER}/key", "/home/alice/a\nb"}) {
            s["keyFile"] = QString::fromUtf8(refused);
            QCOMPARE(sftp::validate(s).details.value("field").toString(), QString("keyFile"));
        }
        s["keyFile"] = 7;
        QCOMPARE(sftp::validate(s).details.value("field").toString(), QString("keyFile"));
        sftp::Resolved r;
        r.host = "files.example.com";
        r.port = 2222;
        r.user = "alice";
        r.agent = true;
        r.identityFiles = {"/home/alice/keys/deploy_ed25519", "/home/alice/.ssh/id_rsa"};
        r.chosenKey = "/home/alice/keys/deploy_ed25519";
        QCOMPARE(sftp::resolvedLine(r, false), QString("Connects to files.example.com:2222 as alice with key deploy_ed25519"));
    }
    // A password typed or pasted into an address never stays in it.
    void passwordsAreLeftOutOfAddresses() {
        bool had = false;
        QCOMPARE(sftp::withoutPassword("sftp://alice:pw@files.example.com:2222/srv", &had), QString("sftp://alice@files.example.com:2222/srv"));
        QVERIFY(had);
        QCOMPARE(sftp::withoutPassword("alice:p@ss@files.example.com:/srv", &had), QString("alice@files.example.com:/srv"));
        QCOMPARE(sftp::withoutPassword("alice@files.example.com:/srv", &had), QString("alice@files.example.com:/srv"));
        QVERIFY(!had);
        // A percent-encoded separator counts as one, in either case.
        QCOMPARE(sftp::withoutPassword("sftp://alice%3Apw@files.example.com/x", &had), QString("sftp://alice@files.example.com/x"));
        QVERIFY(had);
        QCOMPARE(sftp::withoutPassword("alice%3apw@files.example.com:/srv", &had), QString("alice@files.example.com:/srv"));
        QVERIFY(had);
        QCOMPARE(sftp::withoutPassword("sftp://alice@files.example.com/a%3Ab", &had), QString("sftp://alice@files.example.com/a%3Ab"));
        QVERIFY(!had);
        QCOMPARE(sftp::withoutUserInfo("https://u:p@files.example.com/shots/", &had), QString("https://files.example.com/shots/"));
        QVERIFY(had);
    }
    void hostKeysReadAsSshKeygenShowsThem() {
        // The fingerprint below is what ssh-keygen -lf prints for this public line.
        const QString line = "[127.0.0.1]:18380 ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIFIE1eeuTiZD8O0K7jUXHFl1IBU5HCpFTlDsB6zPqGo0";
        QCOMPARE(sftp::fingerprintOfLine(line), QString("ED25519 SHA256:lKD1cde7y8vs6nPz/4s3tCa5I1qSUf7Et8Vb93KG/90"));
        QCOMPARE(sftp::hostOfLine(line), QString("[127.0.0.1]:18380"));
        QVERIFY(sftp::fingerprintValid(sftp::fingerprintOfLine(line)));
        QVERIFY(sftp::fingerprintOfLine("h ssh-ed25519 !!!").isEmpty());
    }
    void serverRepliesAreBounded() {
        using namespace sftp::wire;
        QString error;
        // A length beyond the bound is refused before anything is buffered for it.
        Framer huge;
        huge.append(u32(maximumPacket + 1) + "x");
        QVERIFY(!huge.next(&error));
        QVERIFY(!error.isEmpty());
        // Shell output before SFTP starts reads as an absurd length, not as a packet.
        Framer noise;
        error.clear();
        noise.append("Welcome to the server\n");
        QVERIFY(!noise.next(&error));
        QVERIFY(!error.isEmpty());
        // A name list may not claim more entries than the bound, nor strings longer than the packet.
        Framer names;
        names.append(packet(Name, u32(7) + u32(maximumNames + 1)));
        const auto body = names.next(&error);
        QVERIFY(body);
        QVERIFY(!parse(*body, &error));
        QVERIFY(!parse(QByteArray(1, char(Handle)) + u32(1) + u32(4000), &error));
        // A status may end after its code, as version 3 servers send it.
        const auto status = parse(QByteArray(1, char(Status)) + u32(9) + u32(Failure), &error);
        QVERIFY(status);
        QCOMPARE(status->code, quint32(Failure));
        // Two packets in one read come out one at a time.
        Framer two;
        two.append(packet(Status, u32(1) + u32(Ok)) + packet(Status, u32(2) + u32(Eof)));
        QCOMPARE(parse(*two.next(&error), &error)->id, quint32(1));
        QCOMPARE(parse(*two.next(&error), &error)->code, quint32(Eof));
        QVERIFY(!two.next(&error));
    }
    void privateKeyInspectionClassifiesFormats() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto marker = [](const char* edge, const char* kind) {
            QByteArray out = "-----";
            out += edge;
            out += ' ';
            if (kind && *kind) { out += kind; out += ' '; }
            out += "PRIVATE";
            out += ' ';
            out += "KEY-----";
            return out;
        };
        auto sshStr = [&](const QByteArray& s) { return u32(quint32(s.size())) + s; };
        auto makeOpenSshKey = [&](const QByteArray& cipher, const QByteArray& kdf, const QList<QByteArray>& types) {
            QByteArray blob("openssh-key-v1", 15);  // includes NUL terminator
            blob += sshStr(cipher) + sshStr(kdf) + sshStr({}) + u32(quint32(types.size()));
            for (const auto& t : types) blob += sshStr(sshStr(t) + sshStr("pubdata"));
            blob += sshStr("private-padding");
            return marker("BEGIN", "OPENSSH") + "\n" + blob.toBase64() + "\n" + marker("END", "OPENSSH") + "\n";
        };
        auto writeKey = [&](const QString& name, const QByteArray& content) -> QString {
            const auto path = dir.filePath(name);
            QFile f(path);
            if (!f.open(QIODevice::WriteOnly)) return {};
            if (f.write(content) != content.size()) return {};
            f.close();
            if (!QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner)) return {};
            return path;
        };

        using sftp::PrivateKeyKind;
        QCOMPARE(sftp::inspectPrivateKey(writeKey("ed25519_plain", makeOpenSshKey("none", "none", {"ssh-ed25519"}))), PrivateKeyKind::SoftwarePlain);
        QCOMPARE(sftp::inspectPrivateKey(writeKey("ed25519_enc", makeOpenSshKey("aes256-ctr", "bcrypt", {"ssh-ed25519"}))), PrivateKeyKind::SoftwareEncrypted);
        QCOMPARE(sftp::inspectPrivateKey(writeKey("rsa_plain", makeOpenSshKey("none", "none", {"ssh-rsa"}))), PrivateKeyKind::SoftwarePlain);
        QCOMPARE(sftp::inspectPrivateKey(writeKey("ecdsa_plain", makeOpenSshKey("none", "none", {"ecdsa-sha2-nistp256"}))), PrivateKeyKind::SoftwarePlain);
        QCOMPARE(sftp::inspectPrivateKey(writeKey("sk_ed25519_plain", makeOpenSshKey("none", "none", {"sk-ssh-ed25519@openssh.com"}))), PrivateKeyKind::SecurityKey);
        QCOMPARE(sftp::inspectPrivateKey(writeKey("sk_ed25519_enc", makeOpenSshKey("aes256-ctr", "bcrypt", {"sk-ssh-ed25519@openssh.com"}))), PrivateKeyKind::SecurityKey);
        QCOMPARE(sftp::inspectPrivateKey(writeKey("sk_ecdsa", makeOpenSshKey("none", "none", {"sk-ecdsa-sha2-nistp256@openssh.com"}))), PrivateKeyKind::SecurityKey);
        QCOMPARE(sftp::inspectPrivateKey(writeKey("mixed_sk", makeOpenSshKey("none", "none", {"ssh-ed25519", "sk-ssh-ed25519@openssh.com"}))), PrivateKeyKind::SecurityKey);
        QCOMPARE(sftp::inspectPrivateKey(writeKey("unknown_alg", makeOpenSshKey("none", "none", {"custom-hw-key@example.com"}))), PrivateKeyKind::Unknown);

        QCOMPARE(sftp::inspectPrivateKey(writeKey("pem_rsa_plain", marker("BEGIN", "RSA") + "\nQUFBQQ==\n" + marker("END", "RSA") + "\n")), PrivateKeyKind::SoftwarePlain);
        QCOMPARE(sftp::inspectPrivateKey(writeKey("pem_rsa_enc", marker("BEGIN", "RSA") + "\nProc-Type: 4,ENCRYPTED\nDEK-Info: AES-128-CBC,00\n\nQUFBQQ==\n" + marker("END", "RSA") + "\n")), PrivateKeyKind::SoftwareEncrypted);
        QCOMPARE(sftp::inspectPrivateKey(writeKey("pkcs8_plain", marker("BEGIN", "") + "\nQUFBQQ==\n" + marker("END", "") + "\n")), PrivateKeyKind::SoftwarePlain);
        QCOMPARE(sftp::inspectPrivateKey(writeKey("pkcs8_enc", marker("BEGIN", "ENCRYPTED") + "\nQUFBQQ==\n" + marker("END", "ENCRYPTED") + "\n")), PrivateKeyKind::SoftwareEncrypted);

        QCOMPARE(sftp::inspectPrivateKey(writeKey("pub.pub", "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIA alice@host\n")), PrivateKeyKind::Unknown);
        QCOMPARE(sftp::inspectPrivateKey(writeKey("truncated", marker("BEGIN", "OPENSSH") + "\nQUFBQQ==\n")), PrivateKeyKind::Unknown);
        QCOMPARE(sftp::inspectPrivateKey(writeKey("garbage", "not a key\n")), PrivateKeyKind::Unknown);
        QCOMPARE(sftp::inspectPrivateKey(dir.filePath("missing")), PrivateKeyKind::Unknown);
    }
    void poolAuthClassificationProtectsInteractiveAndAgentKeys() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        auto marker = [](const char* edge, const char* kind) {
            QByteArray out = "-----";
            out += edge;
            out += ' ';
            if (kind && *kind) { out += kind; out += ' '; }
            out += "PRIVATE";
            out += ' ';
            out += "KEY-----";
            return out;
        };
        auto sshStr = [&](const QByteArray& s) { return u32(quint32(s.size())) + s; };
        auto writeOpenSshKey = [&](const QString& name, const QByteArray& cipher, const QByteArray& kdf, const QByteArray& type) -> QString {
            QByteArray blob("openssh-key-v1", 15);
            blob += sshStr(cipher) + sshStr(kdf) + sshStr({}) + u32(1) + sshStr(sshStr(type) + sshStr("pubdata")) + sshStr("priv");
            const auto path = dir.filePath(name);
            QFile f(path);
            if (!f.open(QIODevice::WriteOnly)) return {};
            const auto payload = marker("BEGIN", "OPENSSH") + "\n" + blob.toBase64() + "\n" + marker("END", "OPENSSH") + "\n";
            if (f.write(payload) != payload.size()) return {};
            f.close();
            if (!QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner)) return {};
            return path;
        };

        const auto plainKey = writeOpenSshKey("plain_ed25519", "none", "none", "ssh-ed25519");
        const auto encKey = writeOpenSshKey("enc_ed25519", "aes256-ctr", "bcrypt", "ssh-ed25519");
        const auto skPlain = writeOpenSshKey("sk_plain", "none", "none", "sk-ssh-ed25519@openssh.com");
        const auto skEnc = writeOpenSshKey("sk_enc", "aes256-ctr", "bcrypt", "sk-ecdsa-sha2-nistp256@openssh.com");
        QVERIFY(!plainKey.isEmpty() && !encKey.isEmpty() && !skPlain.isEmpty() && !skEnc.isEmpty());

        using sftp::ExtraAuthMode;
        sftp::Resolved base;
        base.host = "files.example.com";
        base.user = "alice";
        base.agent = false;

        // Stored password answered via askpass: safe with or without a desktop agent.
        QCOMPARE(sftp::classifyPoolAuth(base, {}, true, false, {"password"}, {}), ExtraAuthMode::PasswordOnly);
        auto withAgent = base;
        withAgent.agent = true;
        QCOMPARE(sftp::classifyPoolAuth(withAgent, {}, true, false, {"password"}, {}), ExtraAuthMode::PasswordOnly);
        // 2FA (passphrase + password) or any interactive notice fails closed.
        QCOMPARE(sftp::classifyPoolAuth(base, {encKey}, true, true, {"passphrase", "password"}, encKey), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(base, {}, true, false, {"touch", "password"}, {}), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(base, {}, true, false, {"other", "password"}, {}), ExtraAuthMode::None);

        // Plain non-SK key: safe ONLY when no agent is available.
        QCOMPARE(sftp::classifyPoolAuth(base, {plainKey}, false, false, {}, {}), ExtraAuthMode::LocalKeyOnly);
        QCOMPARE(sftp::classifyPoolAuth(withAgent, {plainKey}, false, false, {}, {}), ExtraAuthMode::None);
        auto unresolvedAgent = base;
        unresolvedAgent.agentUnresolved = true;
        QCOMPARE(sftp::classifyPoolAuth(unresolvedAgent, {plainKey}, false, false, {}, {}), ExtraAuthMode::None);

        // Encrypted non-SK key with stored passphrase answered directly by askpass: safe even with desktop agent.
        QCOMPARE(sftp::classifyPoolAuth(withAgent, {encKey}, false, true, {"passphrase"}, encKey), ExtraAuthMode::LocalKeyOnly);
        // Encrypted key NOT decrypted via askpass (unlocked in agent) or without stored passphrase stays single-worker.
        QCOMPARE(sftp::classifyPoolAuth(withAgent, {encKey}, false, true, {}, {}), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(withAgent, {encKey}, false, false, {}, {}), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(base, {encKey}, false, false, {}, {}), ExtraAuthMode::None);

        // FIDO/sk-* keys ALWAYS stay single-worker, even without an agent or with a stored passphrase.
        QCOMPARE(sftp::classifyPoolAuth(base, {skPlain}, false, false, {}, {}), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(base, {skEnc}, false, true, {"passphrase"}, skEnc), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(base, {plainKey, skPlain}, false, false, {}, {}), ExtraAuthMode::None);

        // Agent-only, empty/unknown, proxy, PKCS#11, hostbased, or unresolved IdentityFile stay single-worker.
        QCOMPARE(sftp::classifyPoolAuth(withAgent, {}, false, false, {}, {}), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(base, {}, false, false, {}, {}), ExtraAuthMode::None);
        const QByteArray pubkeyVerbose = "debug1: Connecting to sftp.example\r\nAuthenticated to sftp.example ([203.0.113.10]:22) using \"publickey\".\r\n";
        const QByteArray pubkeyProxyVerbose = "debug1: Connecting to sftp.example\r\nAuthenticated to sftp.example (via proxy) using \"publickey\".\r\n";
        const QByteArray passwordVerbose = "Authenticated to sftp.example ([203.0.113.10]:22) using \"password\".\r\n";
        const QByteArray gssapiVerbose = "Authenticated to sftp.example ([203.0.113.10]:22) using \"gssapi-with-mic\".\r\n";
        const QByteArray partialPubkeyVerbose = "Authenticated using \"gssapi-with-mic\" with partial success.\r\nAuthenticated to sftp.example ([203.0.113.10]:22) using \"publickey\".\r\n";
        const QByteArray partialPasswordVerbose = "Authenticated using \"publickey\" with partial success.\r\nAuthenticated to sftp.example ([203.0.113.10]:22) using \"password\".\r\n";
        const QByteArray conflictingVerbose = "Authenticated to sftp.example ([203.0.113.10]:22) using \"publickey\".\r\nAuthenticated to sftp.example ([203.0.113.10]:22) using \"gssapi-with-mic\".\r\n";

        // Debian/Ubuntu/Fedora enable GSSAPIAuthentication yes by default: password and encrypted
        // local keys still pool (askpass already proved GSSAPI wasn't used), and plain local keys
        // pool ONLY when `ssh -v` proves `publickey` succeeded (real Kerberos/GSSAPI stays at 1).
        auto distroGssapi = base;
        distroGssapi.gssapi = true;
        QCOMPARE(sftp::classifyPoolAuth(distroGssapi, {}, true, false, {"password"}, {}, passwordVerbose), ExtraAuthMode::PasswordOnly);
        auto distroGssapiAgent = withAgent;
        distroGssapiAgent.gssapi = true;
        QCOMPARE(sftp::classifyPoolAuth(distroGssapiAgent, {}, true, false, {"password"}, {}, passwordVerbose), ExtraAuthMode::PasswordOnly);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapiAgent, {encKey}, false, true, {"passphrase"}, encKey, pubkeyVerbose), ExtraAuthMode::LocalKeyOnly);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapi, {plainKey}, false, false, {}, {}, pubkeyVerbose), ExtraAuthMode::LocalKeyOnly);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapi, {plainKey}, false, false, {}, {}, pubkeyProxyVerbose), ExtraAuthMode::LocalKeyOnly);
        // Real Kerberos/GSSAPI login, missing -v proof, partial-auth 2FA, or conflicting lines stay single-worker.
        QCOMPARE(sftp::classifyPoolAuth(distroGssapi, {plainKey}, false, false, {}, {}, gssapiVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapi, {plainKey}, false, false, {}, {}, {}), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapi, {plainKey}, false, false, {}, {}, partialPubkeyVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapi, {}, true, false, {"password"}, {}, partialPasswordVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(base, {}, true, false, {"password"}, {}, partialPasswordVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapi, {plainKey}, false, false, {}, {}, conflictingVerbose), ExtraAuthMode::None);
        // Agent, unresolved agent, and SK/FIDO keys remain strictly single-worker even with gssapi + pubkey proof.
        QCOMPARE(sftp::classifyPoolAuth(distroGssapiAgent, {plainKey}, false, false, {}, {}, pubkeyVerbose), ExtraAuthMode::None);
        auto distroUnresolvedAgent = distroGssapi;
        distroUnresolvedAgent.agentUnresolved = true;
        QCOMPARE(sftp::classifyPoolAuth(distroUnresolvedAgent, {plainKey}, false, false, {}, {}, pubkeyVerbose), ExtraAuthMode::None);

        // #4616: `ssh -v` says whose key the server accepted. A key file ssh read itself pools beside a
        // running agent; a key the agent holds doesn't, also when a key file was accepted before it.
        const QByteArray byFile = "debug1: Offering public key: /home/alice/.ssh/id ED25519 SHA256:c3ludGhldGlj explicit\r\ndebug1: Server accepts key: /home/alice/.ssh/id ED25519 SHA256:c3ludGhldGlj explicit\r\n";
        const QByteArray byAgent = "debug1: Server accepts key: /home/alice/.ssh/id ED25519 SHA256:c3ludGhldGlj explicit agent\r\n";
        for (const auto& r : {distroGssapiAgent, distroUnresolvedAgent, distroGssapi}) {
            QCOMPARE(sftp::classifyPoolAuth(r, {plainKey}, false, false, {}, {}, byFile + pubkeyVerbose), ExtraAuthMode::LocalKeyOnly);
        }
        QCOMPARE(sftp::classifyPoolAuth(distroGssapiAgent, {plainKey}, false, false, {}, {}, byAgent + pubkeyVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapiAgent, {plainKey}, false, false, {}, {}, byFile + byAgent + pubkeyVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapiAgent, {plainKey}, false, false, {}, {}, byAgent + byFile + pubkeyVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapiAgent, {plainKey}, false, false, {}, {}, byFile), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapiAgent, {plainKey}, false, false, {}, {}, byFile + gssapiVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapiAgent, {plainKey}, false, false, {}, {}, byFile + partialPubkeyVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapiAgent, {plainKey}, false, false, {"other"}, {}, byFile + pubkeyVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapiAgent, {encKey}, false, false, {}, {}, byFile + pubkeyVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapiAgent, {plainKey, skPlain}, false, false, {}, {}, byFile + pubkeyVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapiAgent, {}, false, false, {}, {}, byFile + pubkeyVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapi, {skPlain}, false, false, {}, {}, pubkeyVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(distroGssapi, {skEnc}, false, true, {"passphrase"}, skEnc, pubkeyVerbose), ExtraAuthMode::None);
        // Even with gssapi=false, non-publickey / partial / conflicting verbose auth fails closed.
        QCOMPARE(sftp::classifyPoolAuth(base, {plainKey}, false, false, {}, {}, gssapiVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(base, {plainKey}, false, false, {}, {}, "Authenticated to sftp.example ([203.0.113.10]:22) using \"none\".\r\n"), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(base, {plainKey}, false, false, {}, {}, partialPubkeyVerbose), ExtraAuthMode::None);
        QCOMPARE(sftp::classifyPoolAuth(base, {plainKey}, false, false, {}, {}, conflictingVerbose), ExtraAuthMode::None);

        for (const auto& mutate : std::initializer_list<std::function<void(sftp::Resolved&)>>{
                 [](auto& r) { r.proxyKind = "ProxyJump"; },
                 [](auto& r) { r.proxyKind = "ProxyCommand"; },
                 [](auto& r) { r.pkcs11 = true; },
                 [](auto& r) { r.hostbased = true; },
                 [](auto& r) { r.identityUnresolved = true; }}) {
            auto r = base;
            mutate(r);
            QCOMPARE(sftp::classifyPoolAuth(r, {plainKey}, false, false, {}, {}, pubkeyVerbose), ExtraAuthMode::None);
            QCOMPARE(sftp::classifyPoolAuth(r, {plainKey}, false, false, {}, {}, pubkeyProxyVerbose), ExtraAuthMode::None);
            if (!r.identityUnresolved)
                QCOMPARE(sftp::classifyPoolAuth(r, {}, true, false, {"password"}, {}, passwordVerbose), ExtraAuthMode::None);
        }

        // Primary ssh arguments pass -v for auth method proof (debug lines stripped by classify();
        // non-debug OpenSSH `Authenticated ...` lines stay harmless to classify()).
        auto s = settings("files.example.com:2222");
        s["user"] = "alice";
        s["keyFile"] = plainKey;
        const auto primaryArgs = sftp::connectionArguments(s, "none");
        QVERIFY(primaryArgs.contains("-v"));
        sftp::FailureContext verboseFail;
        verboseFail.resolved.user = "alice";
        QCOMPARE(sftp::classify("debug1: Connecting to sftp.example\r\nAuthenticated using \"publickey\" with partial success.\r\nalice@sftp.example: Permission denied (password).\r\n", verboseFail).code,
                 QString("ssh_auth_failed"));
        QCOMPARE(sftp::classify("debug1: Connecting to sftp.example\r\nAuthenticated to sftp.example ([203.0.113.10]:22) using \"publickey\".\r\nsubsystem request failed on channel 0\r\n", verboseFail).code,
                 QString("ssh_no_sftp"));

        // Extra-worker ssh arguments strictly lock out the agent and unrelated auth methods.
        const auto pwArgs = sftp::connectionArguments(s, "none", false, ExtraAuthMode::PasswordOnly);
        QVERIFY(!pwArgs.contains("-v"));
        QVERIFY(pwArgs.contains("IdentityAgent=none"));
        QVERIFY(pwArgs.contains("PubkeyAuthentication=no"));
        QVERIFY(pwArgs.contains("GSSAPIAuthentication=no"));
        QVERIFY(pwArgs.contains("HostbasedAuthentication=no"));
        QVERIFY(pwArgs.contains("PreferredAuthentications=password"));
        QVERIFY(!pwArgs.contains("-i"));

        const auto keyArgs = sftp::connectionArguments(s, "none", false, ExtraAuthMode::LocalKeyOnly);
        QVERIFY(!keyArgs.contains("-v"));
        QVERIFY(keyArgs.contains("IdentityAgent=none"));
        QVERIFY(keyArgs.contains("PasswordAuthentication=no"));
        QVERIFY(keyArgs.contains("GSSAPIAuthentication=no"));
        QVERIFY(keyArgs.contains("HostbasedAuthentication=no"));
        QVERIFY(keyArgs.contains("PreferredAuthentications=publickey"));
        QVERIFY(keyArgs.contains("-i"));
    }
    void readHashHandlesOutOfOrderAndShortReads() {
        const QByteArray handle("h-ooo");
        // Out-of-order (reversed & interleaved) replies, both full chunks and combined with short reads.
        for (const bool withShortReads : {false, true}) {
            const QByteArray file = syntheticPayload(400 * 1024 + 777);
            const QByteArray expectedSha = QCryptographicHash::hash(file, QCryptographicHash::Sha256);
            MockSftpSession session([&](int r, int w) {
                int batchIndex = 0;
                ServerRequest req;
                while (readRequest(r, req)) {
                    if (req.type != sftp::wire::Read) {
                        if (!replyControl(w, req, quint64(file.size()))) break;
                        continue;
                    }
                    std::vector<ServerRequest> batch{req};
                    while (batch.size() < 8 && hasInput(r, 5)) {
                        ServerRequest more;
                        if (!readRequest(r, more)) break;
                        if (more.type != sftp::wire::Read) {
                            // Flush queued reads before answering control packet.
                            std::reverse(batch.begin(), batch.end());
                            for (const auto& item : batch) {
                                const quint32 cap = withShortReads ? quint32(((item.offset / 1024) % 5 == 0) ? 4097 : ((item.offset % 3 == 0) ? 11111 : item.length)) : 0;
                                if (!writeAll(w, sliceReply(item.id, file, item.offset, item.length, cap))) return;
                            }
                            batch.clear();
                            if (!replyControl(w, more, quint64(file.size()))) return;
                            break;
                        }
                        batch.push_back(more);
                    }
                    if (batch.empty()) continue;
                    if ((batchIndex++ % 2) == 0) {
                        std::reverse(batch.begin(), batch.end());
                    } else {
                        std::vector<ServerRequest> interleaved;
                        for (size_t i = 1; i < batch.size(); i += 2) interleaved.push_back(batch[i]);
                        for (size_t i = 0; i < batch.size(); i += 2) interleaved.push_back(batch[i]);
                        batch = std::move(interleaved);
                    }
                    for (const auto& item : batch) {
                        quint32 cap = 0;
                        if (withShortReads) {
                            if (item.offset == 0) cap = 1;
                            else if ((item.offset % 4096) == 0) cap = 9973;
                            else if ((item.offset % 7) == 0) cap = 4096;
                        }
                        if (!writeAll(w, sliceReply(item.id, file, item.offset, item.length, cap))) return;
                    }
                }
            });
            QVERIFY(session.ok);
            std::atomic_bool cancel{false};
            sftp::Client client(session.ssh, &cancel);
            QCryptographicHash hash(QCryptographicHash::Sha256);
            qint64 size = -1;
            sftp::Client::Status st;
            QVERIFY(!client.readHash(handle, qint64(file.size()) + 4096, hash, size, st));
            QCOMPARE(st.code, quint32(sftp::wire::Ok));
            QCOMPARE(size, qint64(file.size()));
            QCOMPARE(hash.result(), expectedSha);
            QVERIFY(!client.close(handle, st));
            QCOMPARE(st.code, quint32(sftp::wire::Ok));
            session.finish();
        }
    }
    void readHashRejectsLostConnectionsAndInvalidReplies() {
        const QByteArray handle("h-err");
        const QByteArray file = syntheticPayload(256 * 1024);
        // 2. Connection lost (EOF) mid-read: returns sftp_connection_lost and marks client broken.
        {
            MockSftpSession session([&](int r, int w) {
                int served = 0;
                ServerRequest req;
                while (readRequest(r, req)) {
                    if (req.type == sftp::wire::Read && served < 2) {
                        ++served;
                        if (!writeAll(w, sliceReply(req.id, file, req.offset, req.length))) return;
                    } else {
                        return;  // close write end -> EOF
                    }
                }
            });
            QVERIFY(session.ok);
            std::atomic_bool cancel{false};
            sftp::Client client(session.ssh, &cancel);
            QCryptographicHash hash(QCryptographicHash::Sha256);
            qint64 size = 0;
            sftp::Client::Status st;
            const auto err = client.readHash(handle, qint64(file.size()) + 4096, hash, size, st);
            QCOMPARE(err.code, QString("sftp_connection_lost"));
            QVERIFY(client.broken());
            session.finish();
        }
        // 5. Protocol violations: unexpected reply type, empty Data, > readChunk_ Data, and > req.length on gap re-read.
        enum class BadReply { HandleType, EmptyData, OverChunk, OverGapLength };
        for (const auto bad : {BadReply::HandleType, BadReply::EmptyData, BadReply::OverChunk, BadReply::OverGapLength}) {
            MockSftpSession session([&](int r, int w) {
                ServerRequest req;
                while (readRequest(r, req)) {
                    if (req.type != sftp::wire::Read) continue;
                    if (bad == BadReply::HandleType) {
                        writeAll(w, sftpPacket(sftp::wire::Handle, be32(req.id) + sftpStr("bad")));
                        while (readRequest(r, req)) {}
                        return;
                    }
                    if (bad == BadReply::EmptyData) {
                        writeAll(w, sftpData(req.id, {}));
                        while (readRequest(r, req)) {}
                        return;
                    }
                    if (bad == BadReply::OverChunk) {
                        writeAll(w, sftpData(req.id, QByteArray(qsizetype(req.length) + 1, 'x')));
                        while (readRequest(r, req)) {}
                        return;
                    }
                    // OverGapLength: return short read on offset 0, then return req.length + 1 (still <= 32 KiB) on the gap.
                    if (req.offset == 0) {
                        if (!writeAll(w, sftpData(req.id, QByteArray(1000, 'a')))) return;
                    } else if (req.offset == 1000) {
                        writeAll(w, sftpData(req.id, QByteArray(qsizetype(req.length) + 1, 'b')));
                        while (readRequest(r, req)) {}
                        return;
                    } else {
                        if (!writeAll(w, sliceReply(req.id, file, req.offset, req.length))) return;
                    }
                }
            });
            QVERIFY(session.ok);
            std::atomic_bool cancel{false};
            sftp::Client client(session.ssh, &cancel);
            QCryptographicHash hash(QCryptographicHash::Sha256);
            qint64 size = 0;
            sftp::Client::Status st;
            const auto err = client.readHash(handle, qint64(file.size()), hash, size, st);
            QCOMPARE(err.code, QString("sftp_protocol"));
            QVERIFY(client.broken());
            session.finish();
        }
    }
};
QTEST_APPLESS_MAIN(SftpRulesTest)
#include "test_sftp_rules.moc"
