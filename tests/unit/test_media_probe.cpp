#include "record/MediaProbe.h"
#include "putgd/strings/record.h"
#include <QTest>

class MediaProbeTest : public QObject {
    Q_OBJECT
private slots:
    void imageCopyTargetsReportsWindowReasonWhenToplevelCaptureMissing() {
        const QString windowWhy = putgd::strings::record::image_copy_source::window_recording_needs_ext_foreign();

        QJsonArray targets;
        QJsonObject reasons;
        putgd::record::imageCopyTargets(1, false, windowWhy, &targets, &reasons);
        QCOMPARE(targets, (QJsonArray{"monitor", "desktop", "region"}));
        QCOMPARE(reasons.size(), 1);
        QCOMPARE(reasons["window"].toString(), windowWhy);

        QJsonArray multiTargets;
        QJsonObject multiReasons;
        putgd::record::imageCopyTargets(2, false, windowWhy, &multiTargets, &multiReasons);
        QCOMPARE(multiTargets, (QJsonArray{"monitor", "region"}));
        QCOMPARE(multiReasons.size(), 2);
        QCOMPARE(multiReasons["desktop"].toString(), putgd::strings::record::failure::single_monitor_only());
        QCOMPARE(multiReasons["window"].toString(), windowWhy);

        QJsonArray allTargets;
        QJsonObject noReasons;
        putgd::record::imageCopyTargets(1, true, QString{}, &allTargets, &noReasons);
        QCOMPARE(allTargets, (QJsonArray{"monitor", "desktop", "region", "window"}));
        QVERIFY(noReasons.isEmpty());
    }
};

QTEST_GUILESS_MAIN(MediaProbeTest)
#include "test_media_probe.moc"
