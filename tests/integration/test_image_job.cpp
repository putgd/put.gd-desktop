#include "core/ImageJob.h"
#include <QFileInfo>
#include <QTest>
#include <QBuffer>
#include <QImage>
#include <QFile>
#include <QTemporaryDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <utility>

using namespace putgd;
namespace {
QByteArray imageBytes(const char* format) {
    QImage image(32,16,QImage::Format_ARGB32);
    image.fill(Qt::blue);
    image.setPixelColor(8,8,Qt::red);
    QByteArray bytes; QBuffer buffer(&bytes); buffer.open(QIODevice::WriteOnly);
    return image.save(&buffer,format) ? bytes : QByteArray{};
}
}
class ImageJobTest : public QObject {
    Q_OBJECT
    static QString fixture(){return QString::fromUtf8(PUTGD_IMAGE_JOB_FIXTURE);}
    static QJsonObject record(const QString& path){QFile file(path);if(!file.open(QIODevice::ReadOnly))return {};return QJsonDocument::fromJson(file.readAll()).object();}
    static void verifyDrained(const QString& path){
        const auto value=record(path);QVERIFY(!value.isEmpty());
        const auto pid=value["pid"].toInteger();QVERIFY(pid>0);
        QVERIFY2(!QFileInfo::exists("/proc/"+QString::number(pid)),"ImageJob returned while its helper still exists");
        const auto directory=value["jobDirectory"].toString();QVERIFY(directory.startsWith("/tmp/pgi-"));
        QVERIFY2(!QFileInfo::exists(directory),"Private image-job files survived completion");
    }
    static void fixtureMode(const QByteArray& mode,const QString& recordPath){
        qputenv("PUTGD_TEST_IMAGE_JOB_MODE",mode);qputenv("PUTGD_TEST_IMAGE_JOB_RECORD",QFile::encodeName(recordPath));
    }
private slots:
    void cleanup(){qunsetenv("PUTGD_TEST_IMAGE_JOB_MODE");qunsetenv("PUTGD_TEST_IMAGE_JOB_RECORD");}
    // The helper is untrusted: one representative of each failure class fails closed, and
    // leaves no helper process or private job files behind. Only the timeout row has a
    // short deadline; the others get one a slow machine cannot reach first (#1417).
    void helperFailures_data(){
        QTest::addColumn<QByteArray>("mode");QTest::addColumn<QString>("code");QTest::addColumn<int>("deadlineMs");
        QTest::newRow("stale-nonce")<<QByteArray("stale-nonce")<<QString("image_job_protocol")<<60000;
        QTest::newRow("crash-after-result")<<QByteArray("crash-after-result")<<QString("image_job_exit")<<60000;
        QTest::newRow("output-permissions")<<QByteArray("output-permissions")<<QString("image_job_io")<<60000;
        QTest::newRow("stall")<<QByteArray("stall")<<QString("image_job_timeout")<<500;
    }
    void helperFailures(){
        QFETCH(QByteArray,mode);QFETCH(QString,code);QFETCH(int,deadlineMs);QTemporaryDir dir;QVERIFY(dir.isValid());
        const auto path=dir.filePath("record.json");fixtureMode(mode,path);Error error;
        QVERIFY(ImageJob(fixture(),deadlineMs).discover(error).isEmpty());QCOMPARE(error.code,code);
        verifyDrained(path);
    }
    void privateInputReplacementFailsClosed(){
        QTemporaryDir dir;QVERIFY(dir.isValid());const auto path=dir.filePath("record.json");fixtureMode("replace-input",path);
        Error error;QVERIFY(ImageJob(fixture(),60000).decode(imageBytes("PNG"),ResourceLimits{},error).isNull());
        QCOMPARE(error.code,QString("image_job_io"));verifyDrained(path);
    }
    void formatHintAndAutoDetectFallbackWorkOnRealHelper(){
        const QString helper=QString::fromUtf8(PUTGD_PRODUCT_UI_PATH);
        Error error;
        // 1. Magic-hinted JPEG decodes cleanly through the real putgd-ui helper.
        const auto jpg=imageBytes("JPEG");QVERIFY(!jpg.isEmpty());
        const auto decodedJpg=ImageJob(helper,60000).decode(jpg,ResourceLimits{},error);
        QVERIFY2(!error,qPrintable(error.code));QCOMPARE(decodedJpg.size(),QSize(32,16));
        // 2. Unknown magic bytes (raw PPM "P6", not in magicImageFormatHint) fall back
        //    to full QImageReader auto-detection and still decode identically.
        QByteArray ppm("P6\n4 3\n255\n");
        for(int i=0;i<12;++i)ppm.append(QByteArray("\x10\x80\xf0",3));
        const auto decodedPpm=ImageJob(helper,60000).decode(ppm,ResourceLimits{},error);
        QVERIFY2(!error,qPrintable(error.code));QCOMPARE(decodedPpm.size(),QSize(4,3));
        QCOMPARE(decodedPpm.pixelColor(2,1),QColor(0x10,0x80,0xf0));
        // 3. Misleading extension (.jpg containing PPM bytes) on preview() falls back cleanly.
        QTemporaryDir dir;QVERIFY(dir.isValid());
        const auto fakeJpg=dir.filePath("misleading.jpg");
        QFile f(fakeJpg);QVERIFY(f.open(QIODevice::WriteOnly));QCOMPARE(f.write(ppm),qint64(ppm.size()));f.close();
        const auto prev=ImageJob(helper,60000).preview(fakeJpg,1000000,1024*1024,error,false);
        QVERIFY2(!error,qPrintable(error.code));QVERIFY(!prev.isEmpty());
        QCOMPARE(QImage::fromData(prev,"PNG").pixelColor(0,0),QColor(0x10,0x80,0xf0));
        // 4. High-resolution JPEG preview preserves full 1280x720 detail resolution.
        QImage hd(1600,900,QImage::Format_RGB32);hd.fill(QColor(40,90,160));
        const auto realJpg=dir.filePath("hd.jpg");QVERIFY(hd.save(realJpg,"JPEG",85));
        const auto highPrev=ImageJob(helper,60000).preview(realJpg,1600*900,8*1024*1024,error,true);
        QVERIFY2(!error,qPrintable(error.code));
        QCOMPARE(QImage::fromData(highPrev,"PNG").size(),QSize(1280,720));
    }
    void childEnvironmentUsesGenericThemeAndScrubsDesktopSession(){
        static constexpr const char* vars[]={
            "QT_QPA_PLATFORMTHEME",
            "XDG_CURRENT_DESKTOP",
            "XDG_SESSION_DESKTOP",
            "DESKTOP_SESSION",
            "KDE_FULL_SESSION",
            "GNOME_DESKTOP_SESSION_ID",
        };
        QList<std::pair<const char*,std::pair<bool,QByteArray>>> saved;
        for(const char* name:vars)saved.append({name,{qEnvironmentVariableIsSet(name),qgetenv(name)}});
        const auto restore=qScopeGuard([&]{
            for(const auto& entry:saved){
                if(entry.second.first)qputenv(entry.first,entry.second.second);
                else qunsetenv(entry.first);
            }
        });
        qputenv("QT_QPA_PLATFORMTHEME","kde");
        qputenv("XDG_CURRENT_DESKTOP","KDE");
        qputenv("XDG_SESSION_DESKTOP","plasma");
        qputenv("DESKTOP_SESSION","plasma");
        qputenv("KDE_FULL_SESSION","true");
        qputenv("GNOME_DESKTOP_SESSION_ID","this-is-deprecated");

        QTemporaryDir dir;QVERIFY(dir.isValid());
        const auto path=dir.filePath("env-record.json");
        fixtureMode({},path);
        Error error;
        const auto types=ImageJob(fixture(),60000).discover(error);
        QVERIFY2(!error,qPrintable(error.code));
        QVERIFY(!types.isEmpty());
        verifyDrained(path);
        const auto env=record(path).value("env").toObject();
        QCOMPARE(env.value("QT_QPA_PLATFORM").toString(),QString("offscreen"));
        QCOMPARE(env.value("QT_QPA_PLATFORMTHEME").toString(),QString("generic"));
        for(const char* name:{"XDG_CURRENT_DESKTOP","XDG_SESSION_DESKTOP","DESKTOP_SESSION","KDE_FULL_SESSION","GNOME_DESKTOP_SESSION_ID"}){
            const auto key=QString::fromLatin1(name);
            QVERIFY2(env.contains(key)&&env.value(key).isNull(),name);
        }

        // Real putgd-ui --image-job decodes cleanly across >1 MiB multi-chunk input
        // with parent desktop session variables set.
        QImage noisy(640,600,QImage::Format_RGB32);
        quint32 rng=0x12345678U;
        for(int y=0;y<noisy.height();++y){
            auto* row=reinterpret_cast<QRgb*>(noisy.scanLine(y));
            for(int x=0;x<noisy.width();++x){
                rng^=rng<<13;rng^=rng>>17;rng^=rng<<5;
                row[x]=qRgb(int(rng&255),int((rng>>8)&255),int((rng>>16)&255));
            }
        }
        QByteArray bigPng;QBuffer buffer(&bigPng);QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(noisy.save(&buffer,"PNG"));buffer.close();
        QVERIFY2(bigPng.size()>1024*1024,qPrintable(QString("expected >1 MiB PNG, got %1").arg(bigPng.size())));
        const auto decoded=ImageJob(QString::fromUtf8(PUTGD_PRODUCT_UI_PATH),60000).decode(bigPng,ResourceLimits{},error);
        QVERIFY2(!error,qPrintable(error.code));
        QCOMPARE(decoded.size(),noisy.size());
        QCOMPARE(decoded.pixelColor(17,29),noisy.pixelColor(17,29));
    }
};
QTEST_GUILESS_MAIN(ImageJobTest)
#include "test_image_job.moc"
