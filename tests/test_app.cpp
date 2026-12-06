#include "exif_reader.h"

#include <QtTest/QtTest>

using namespace clona;

/// Application code that needs no window: texts for the user.
class TestApp : public QObject
{
	Q_OBJECT

private slots:
	void testDescribeGainMap()
	{
		GainMapParams params;
		params.hdrCapacityMax = 2.34f;
		QCOMPARE(describeGainMap(params), QStringLiteral("Ultra HDR (+2.3 EV Gain Map)"));
	}
};

QTEST_GUILESS_MAIN(TestApp)
#include "test_app.moc"
