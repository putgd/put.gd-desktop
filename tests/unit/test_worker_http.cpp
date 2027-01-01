#include "storage/worker/WorkerHttpClient.h"
#include <QNetworkCookie>
#include <QTemporaryFile>
#include <QTest>

using namespace putgd::worker;

class WorkerHttpTest final : public QObject {
    Q_OBJECT
private slots:
    void emptyBodyKeepsReplayGuardWithoutSendingBytes() {
        OneShotBody body({}, {}, 0, {});
        QVERIFY(body.open(QIODevice::ReadOnly));
        QCOMPARE(body.total(), 0);
        QCOMPARE(body.size(), 1);
        QVERIFY(body.isSequential());
        QVERIFY(body.readAll().isEmpty());
        QVERIFY(body.atEnd());
        QVERIFY(!body.reset());
    }

    void fileIsFramedExactlyOnce() {
        QTemporaryFile file;
        QVERIFY(file.open());
        QCOMPARE(file.write("abcdef"), 6);
        file.close();
        OneShotBody body("pre", file.fileName(), 4, "post");
        QVERIFY(body.open(QIODevice::ReadOnly));
        QCOMPARE(body.total(), 11);
        QCOMPARE(body.read(5), QByteArray("preab"));
        QCOMPARE(body.readAll(), QByteArray("cdpost"));
        QVERIFY(body.consumed());
        QVERIFY(body.atEnd());
        QVERIFY(!body.reset());
    }

    void emptySliceDoesNotOpenOrSeek() {
        OneShotBody empty(QString(), 23, 0);
        QVERIFY(empty.open(QIODevice::ReadOnly));
        QCOMPARE(empty.total(), 0);
        QCOMPARE(empty.size(), 1);
        QVERIFY(empty.atEnd());
        QVERIFY(!empty.reset());
    }

    void readsOnlyTheRequestedSlice() {
        QTemporaryFile file;
        QVERIFY(file.open());
        QCOMPARE(file.write("abcdef"), 6);
        file.close();
        OneShotBody slice(file.fileName(), 2, 3);
        QVERIFY(slice.open(QIODevice::ReadOnly));
        QCOMPARE(slice.readAll(), QByteArray("cde"));
        QCOMPARE(slice.bytesConsumed(), 3);
        QVERIFY(!slice.reset());
    }

    void nestedCleanupRestoresCancellation() {
        bool shielded = false;
        {
            CancelShield outer(shielded);
            { CancelShield inner(shielded); }
            QVERIFY(shielded);
        }
        QVERIFY(!shielded);
    }

    void rangeChecksRespectCaseAndUploadBounds() {
        qint64 next = -1;
        QCOMPARE(parseConfirmedOffset({}, 8, next), RangeParseStatus::Empty);
        QCOMPARE(next, 0);
        QCOMPARE(parseConfirmedOffset("Bytes=0-7", 8, next), RangeParseStatus::Malformed);
        QCOMPARE(parseConfirmedOffset("Bytes=0-7", 8, next, Qt::CaseInsensitive), RangeParseStatus::Valid);
        QCOMPARE(next, 8);
        QCOMPARE(parseConfirmedOffset("bytes=0-8", 8, next), RangeParseStatus::OutOfRange);
        QCOMPARE(parseConfirmedOffset("bytes=0-9223372036854775807", 8, next), RangeParseStatus::OutOfRange);
    }

    void ignoresResponseCookies() {
        CookieFreeManager manager;
        auto& jar = *manager.cookieJar();
        const QUrl origin(QStringLiteral("https://example.test"));
        QVERIFY(!jar.setCookiesFromUrl({QNetworkCookie("sample", "one")}, origin));
        QVERIFY(jar.cookiesForUrl(origin).isEmpty());
    }
};

QTEST_GUILESS_MAIN(WorkerHttpTest)
#include "test_worker_http.moc"
