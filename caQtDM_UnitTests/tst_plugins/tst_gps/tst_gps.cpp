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

    qint64 timestamp = 0;
    QVERIFY(!gps.pvGetTimestampMs(latitude, timestamp));
    const qint64 firstFix = 1700000000123LL;
    QGeoPositionInfo fix(QGeoCoordinate(47, 8), QDateTime::fromMSecsSinceEpoch(firstFix, QTimeZone::utc()));
    fix.setAttribute(QGeoPositionInfo::GroundSpeed, 2);
    QVERIFY(QMetaObject::invokeMethod(&gps, "positionUpdated", Qt::DirectConnection, Q_ARG(QGeoPositionInfo, fix)));
    QVERIFY(gps.pvGetTimestampMs(latitude, timestamp));
    QCOMPARE(timestamp, firstFix);
    QVERIFY(gps.pvGetTimestampMs(speed, timestamp));
    QCOMPARE(timestamp, firstFix);
    QVERIFY(!gps.pvGetTimestampMs(setting, timestamp));

    const qint64 secondFix = firstFix + 1000;
    QGeoPositionInfo withoutSpeed(QGeoCoordinate(48, 8),
                                  QDateTime::fromMSecsSinceEpoch(secondFix, QTimeZone::utc()));
    QVERIFY(QMetaObject::invokeMethod(&gps, "positionUpdated", Qt::DirectConnection,
                                     Q_ARG(QGeoPositionInfo, withoutSpeed)));
    QVERIFY(gps.pvGetTimestampMs(latitude, timestamp));
    QCOMPARE(timestamp, secondFix);
    QVERIFY(gps.pvGetTimestampMs(speed, timestamp));
    QCOMPARE(timestamp, firstFix);

    QVERIFY(gps.pvClearMonitor(&speed));
    QVERIFY(!gps.pvGetTimestampMs(speed, timestamp));
    QVERIFY(gps.pvAddMonitor(speed.index, &speed, 5, false));
    QVERIFY(!gps.pvGetTimestampMs(speed, timestamp));
    QVERIFY(gps.TerminateIO());
    QVERIFY(!gps.pvGetTimestampMs(latitude, timestamp));
}

QTEST_GUILESS_MAIN(TestGps)
#include "tst_gps.moc"
