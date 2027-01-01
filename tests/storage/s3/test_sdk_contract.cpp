#include "storage/s3/S3ErrorDiagnostics.h"
#include "storage/s3/TlsCompatibility.h"
#include <QTest>
#include <QTemporaryDir>
#include <QFile>
#if defined(PUTGD_OPENSSL_GROUP_POLICY)
#include <openssl/err.h>
#endif

class SdkContract final : public QObject {
    Q_OBJECT
private slots:
    void transportCodeDoesNotExportSdkMessage() {
        QCOMPARE(putgd::sdkCurlCode("curlCode: 7, private endpoint and secret"), 7);
        QCOMPARE(putgd::sdkCurlCode("curlCode: 35, TLS details"), 35);
        QCOMPARE(putgd::sdkCurlCode("curlCode: 999, future transport"), 999);
        for (const auto input : {"prefix curlCode: 7, secret", "curlCode: -1, secret", "curlCode: +7, secret",
                "curlCode: 7secret, detail", "curlCode: 1000, detail", "curlCode: 7", "curlCode: , detail",
                "curlCode:  7, detail", "curlCode: 7\n, detail", "ordinary SDK failure"})
            QCOMPARE(putgd::sdkCurlCode(input), -1);
    }
    // #2051: only a connection that was never set up (no reply; couldn't connect, or the TLS
    // handshake failed) counts as a request nothing of which reached the server.
    void connectionNeverSetUpIsOnlyConnectAndHandshake() {
        QVERIFY(putgd::s3ConnectionNeverSetUp(-1, "curlCode: 35, SSL connect error; Details: Recv failure: Connection reset by peer"));
        QVERIFY(putgd::s3ConnectionNeverSetUp(-1, "curlCode: 7, Couldn't connect to server"));
        // Resolution, timeouts, a reply lost on a sent request, and certificate failures don't count.
        for (const auto input : {"curlCode: 6, resolve", "curlCode: 28, Timeout", "curlCode: 52, Empty reply from server",
                "curlCode: 55, Send failure", "curlCode: 56, Recv failure", "curlCode: 60, certificate", "ordinary SDK failure"})
            QVERIFY(!putgd::s3ConnectionNeverSetUp(-1, input));
        // A reply came: whatever its text, the server had the request.
        QVERIFY(!putgd::s3ConnectionNeverSetUp(500, "curlCode: 35, SSL connect error"));
        QVERIFY(!putgd::s3ConnectionNeverSetUp(200, "curlCode: 7, Couldn't connect to server"));
    }
    void initialTlsShareCompatibilityPreservesOlderAndOtherBackends() {
        QVERIFY(putgd::smallInitialTlsShare(0x081200, "OpenSSL/3.5.5"));
        QVERIFY(putgd::smallInitialTlsShare(0x074900, "OpenSSL/3.5.0"));
        QVERIFY(putgd::smallInitialTlsShare(0x081200, "OpenSSL/4.0.0"));
        for (const auto backend : {"OpenSSL/3.0.13", "OpenSSL/3.4.9", "LibreSSL/3.5.5",
                "GnuTLS/3.8.9", "Schannel", "GnuTLS/3.8.9 (OpenSSL/3.5.5)",
                "OpenSSL/3.5.5garbage", "OpenSSL/3.5.5 extra", "OpenSSL/3.x.5", "OpenSSL/3.5suffix", "OpenSSL/", ""})
            QVERIFY(!putgd::smallInitialTlsShare(0x081200, backend));
        QVERIFY(!putgd::smallInitialTlsShare(0x074800, "OpenSSL/3.5.5"));
    }
#if defined(PUTGD_OPENSSL_GROUP_POLICY)
    void initialTlsSharePreservesConfiguredSystemGroups() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto path = directory.filePath("openssl.cnf");
        const auto write = [&](const QByteArray& contents) {
            QFile file(path);
            if (!file.open(QIODevice::WriteOnly)) return false;
            return file.write(contents) == contents.size();
        };
        QVERIFY(write("openssl_conf=init\n[init]\nssl_conf=ssl\n[ssl]\nsystem_default=policy\n[policy]\nGroups=P-256\n"));
        QVERIFY(!putgd::defaultSystemTlsGroups(qPrintable(path)));
        QVERIFY(write("openssl_conf=init\n[init]\nssl_conf=ssl\n[ssl]\nsystem_default=policy\n[policy]\nCurves=P-256\n"));
        QVERIFY(!putgd::defaultSystemTlsGroups(qPrintable(path)));
        // Resolve includes and variables with OpenSSL's own parser.
        QFile included(directory.filePath("policy.cnf"));
        QVERIFY(included.open(QIODevice::WriteOnly));
        QVERIFY(included.write("[policy]\nGroups=P-256\n") > 0);
        included.close();
        QVERIFY(write("section=policy\nopenssl_conf=init\n[init]\nssl_conf=ssl\n[ssl]\nsystem_default=${default::section}\n.include " + included.fileName().toUtf8() + "\n"));
        QVERIFY(!putgd::defaultSystemTlsGroups(qPrintable(path)));
        QVERIFY(write("openssl_conf=init\n[init]\nssl_conf=ssl\n[ssl]\nsystem_default=policy\n[policy]\nMinProtocol=TLSv1.2\n"));
        QVERIFY(putgd::defaultSystemTlsGroups(qPrintable(path)));
        QVERIFY(putgd::defaultSystemTlsGroups(""));
        QVERIFY(!putgd::defaultSystemTlsGroups(nullptr));
        QVERIFY(!putgd::defaultSystemTlsGroups(qPrintable(directory.filePath("missing.cnf"))));
        ERR_clear_error();
        ERR_raise(ERR_LIB_USER, 123);
        const auto previous = ERR_peek_last_error();
        QVERIFY(!putgd::defaultSystemTlsGroups(qPrintable(directory.filePath("missing.cnf"))));
        QCOMPARE(ERR_peek_last_error(), previous);
        ERR_clear_error();
    }
#endif
};
QTEST_GUILESS_MAIN(SdkContract)
#include "test_sdk_contract.moc"
