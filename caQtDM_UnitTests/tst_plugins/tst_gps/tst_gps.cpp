#include <QGeoPositionInfo>
#include <QTest>
#include <QTimeZone>
#include "gps_plugin.h"

class TestGps : public QObject
{
    Q_OBJECT

private slots:
    void timestampsFollowPublishedFixes();
};

void TestGps::timestampsFollowPublishedFixes()
{
    MutexKnobData monitors;
    monitors.UpdateMechanism(MutexKnobData::UpdateTimed);
    gpsPlugin gps;
    gps.initCommunicationLayer(&monitors, nullptr, {});

    knobData latitude{};
    knobData speed{};
    knobData setting{};
    const auto addMonitor = [&](knobData &monitor, const char *name) {
        monitor.index = monitors.GetMutexKnobDataIndex();
        qstrncpy(monitor.pv, name, sizeof(monitor.pv));
        return gps.pvAddMonitor(monitor.index, &monitor, 5, false);
    };
    QVERIFY(addMonitor(latitude, "latitude"));
    QVERIFY(addMonitor(speed, "GroundSpeed"));
    QVERIFY(addMonitor(setting, "setLatitude"));
    for (auto *source : gps.findChildren<QGeoPositionInfoSource *>()) source->stopUpdates();

    const auto sample = [&](const knobData &monitor) {
        return monitors.GetMutexKnobData(monitor.index).edata;
    };
    QVERIFY(!sample(latitude).timestampValid);
    const qint64 firstFix = 1700000000123LL;
    QGeoPositionInfo fix(QGeoCoordinate(47, 8), QDateTime::fromMSecsSinceEpoch(firstFix, QTimeZone::utc()));
    fix.setAttribute(QGeoPositionInfo::GroundSpeed, 2);
    QVERIFY(QMetaObject::invokeMethod(&gps, "positionUpdated", Qt::DirectConnection, Q_ARG(QGeoPositionInfo, fix)));
    QVERIFY(sample(latitude).timestampValid);
    QCOMPARE(sample(latitude).timestampMs, firstFix);
    QVERIFY(sample(speed).timestampValid);
    QCOMPARE(sample(speed).timestampMs, firstFix);
    QCOMPARE(sample(speed).rvalue, 2.0);
    QVERIFY(!sample(setting).timestampValid);

    const qint64 secondFix = firstFix + 1000;
    QGeoPositionInfo withoutSpeed(QGeoCoordinate(48, 8),
                                  QDateTime::fromMSecsSinceEpoch(secondFix, QTimeZone::utc()));
    QVERIFY(QMetaObject::invokeMethod(&gps, "positionUpdated", Qt::DirectConnection,
                                     Q_ARG(QGeoPositionInfo, withoutSpeed)));
    QVERIFY(sample(latitude).timestampValid);
    QCOMPARE(sample(latitude).timestampMs, secondFix);
    QCOMPARE(sample(latitude).rvalue, 48.0);
    QVERIFY(sample(speed).timestampValid);
    QCOMPARE(sample(speed).timestampMs, firstFix);
    QCOMPARE(sample(speed).rvalue, 2.0);

    QVERIFY(gps.pvClearMonitor(&speed));
    QVERIFY(!sample(speed).timestampValid);
    QVERIFY(gps.pvAddMonitor(speed.index, &speed, 5, false));
    QVERIFY(!sample(speed).timestampValid);
    QVERIFY(gps.TerminateIO());
    QVERIFY(!sample(latitude).timestampValid);
}

QTEST_GUILESS_MAIN(TestGps)
#include "tst_gps.moc"
