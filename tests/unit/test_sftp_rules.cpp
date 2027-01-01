#include "storage/sftp/SftpCommon.h"
#include "storage/sftp/SftpSsh.h"
#include "storage/sftp/SftpWire.h"
#include <QFile>
#include <QTemporaryDir>
#include <QTest>
#include <QtEndian>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
using namespace putgd;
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
        QVERIFY(why.contains("Password"));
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
    // #4498: a desktop often runs an agent that holds no key. ssh then signs in with the password, and the line says so.
    void anAgentWithoutKeysIsNotWhatSignsIn() {
        QTemporaryDir dir;
        const auto socket = dir.filePath("agent");
        // Answers one request with `reply`, as an agent would, and tells whether it was asked for its keys.
        const auto ask = [&](const QByteArray& reply, bool* asked = nullptr) {
            QFile::remove(socket);
            const int server = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            sockaddr_un address {};
            address.sun_family = AF_UNIX;
            const auto path = QFile::encodeName(socket);
            std::memcpy(address.sun_path, path.constData(), size_t(path.size()));
            if (server < 0 || ::bind(server, reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0 || ::listen(server, 1) != 0) return false;
            std::thread agent([&] {
                const int client = ::accept(server, nullptr, nullptr);
                char request[5] {};
                const auto n = ::recv(client, request, sizeof request, MSG_WAITALL);
                if (asked) *asked = n == 5 && request[3] == 1 && request[4] == 11;
                if (!reply.isEmpty() && ::send(client, reply.constData(), size_t(reply.size()), MSG_NOSIGNAL) < 0) qWarning("no reply sent");
                // An agent keeps the connection open; whoever asked closes it.
                char more;
                if (!reply.isEmpty() && ::recv(client, &more, 1, 0) > 0) qWarning("more than one request");
                ::close(client);
            });
            const bool empty = sftp::agentIsEmpty(socket);
            agent.join();
            ::close(server);
            return empty;
        };
        bool asked = false;
        QVERIFY(ask(packet(12, u32(0)), &asked));
        QVERIFY(asked);
        // One key, a refusal, no answer, or no agent there: it may hold keys, so the line stays as it was.
        QVERIFY(!ask(packet(12, u32(1) + u32(3) + "key" + u32(4) + "name")));
        QVERIFY(!ask(packet(5, {})));
        QVERIFY(!ask({}));
        QVERIFY(!sftp::agentIsEmpty(dir.filePath("none")));
        sftp::Resolved r;
        r.host = "files.example.com";
        r.port = 22;
        r.user = "alice";
        r.agent = true;
        QCOMPARE(sftp::resolvedLine(r, true), QString("Connects to files.example.com as alice with the agent's keys"));
        r.agent = false;
        QCOMPARE(sftp::resolvedLine(r, true), QString("Connects to files.example.com as alice with a password"));
    }
    // A key file ssh would skip says why, in words that say how to fix it, before ssh runs.
    void keyFilesSshCannotUseSayWhy() {
        QTemporaryDir dir;
        const auto write = [&](const QString& name, const QByteArray& content, QFile::Permissions mode) {
            QFile file(dir.filePath(name));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(content);
            file.close();
            QVERIFY(file.setPermissions(mode));
        };
        const auto owner = QFile::ReadOwner | QFile::WriteOwner;
        // A private key's first line, put together here so no key-shaped text sits in the source.
        const QByteArray privateHead = QByteArray("-----BEGIN OPENSSH ") + "PRIVATE " + "KEY-----\n";
        write("id_ed25519", privateHead, owner);
        write("id_ed25519.pub", "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIA alice@laptop\n", owner | QFile::ReadOther | QFile::ReadGroup);
        write("lonely.pub", "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIA alice@laptop\n", owner);
        write("pasted", "ssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAABAQ alice@laptop\n", owner);
        write("tabbed", "ssh-ed25519\tAAAAC3NzaC1lZDI1NTE5AAAAIA alice@laptop\n", owner);
        write("work.ppk", "PuTTY-User-Key-File-3: ssh-ed25519\n", owner);
        write("open", privateHead, owner | QFile::ReadGroup);
        QVERIFY(sftp::keyFileProblem(dir.filePath("id_ed25519")).code.isEmpty());
        // A .pub picked by mistake names the private key next to it.
        QString privateKey;
        QCOMPARE(sftp::keyFileProblem(dir.filePath("id_ed25519.pub"), &privateKey).code, QString("ssh_key_public"));
        QCOMPARE(privateKey, dir.filePath("id_ed25519"));
        QCOMPARE(sftp::keyFileProblem(dir.filePath("lonely.pub"), &privateKey).code, QString("ssh_key_public"));
        QVERIFY(privateKey.isEmpty());
        QCOMPARE(sftp::keyFileProblem(dir.filePath("pasted")).code, QString("ssh_key_public"));
        QCOMPARE(sftp::keyFileProblem(dir.filePath("tabbed")).code, QString("ssh_key_public"));
        QCOMPARE(sftp::keyFileProblem(dir.filePath("work.ppk")).code, QString("ssh_key_putty"));
        // ssh refuses a private key of yours that others can read; the message says how to fix it.
        const auto open = sftp::keyFileProblem(dir.filePath("open"));
        QCOMPARE(open.code, QString("ssh_key_permissions"));
        QVERIFY(open.message.contains("chmod 600") && !open.message.contains(dir.path()));
        QCOMPARE(sftp::keyFileProblem(dir.filePath("gone")).code, QString("ssh_key_missing"));
        QCOMPARE(sftp::keyFileProblem(dir.path()).code, QString("ssh_key_unreadable"));
        // ssh's own refusal of a configured key that is too open reads the same way.
        sftp::FailureContext context;
        context.resolved.user = "alice";
        const auto refused = sftp::classify("Permissions 0644 for '/home/alice/.ssh/id_rsa' are too open.\nIt is required that your private key files are NOT accessible by others.\n"
                                            "alice@files.example.com: Permission denied (publickey).\n", context);
        QCOMPARE(refused.code, QString("ssh_key_permissions"));
        QVERIFY(refused.message.contains("id_rsa") && !refused.message.contains("/home/alice"));
        context.resolved.chosenKey = "/home/alice/keys/deploy_ed25519";
        QVERIFY(sftp::classify("alice@files.example.com: Permission denied (publickey).\n", context).message.contains("with the key deploy_ed25519"));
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
};
QTEST_APPLESS_MAIN(SftpRulesTest)
#include "test_sftp_rules.moc"
