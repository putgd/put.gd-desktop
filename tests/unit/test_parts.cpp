#include "fixtures/Parts.h"
using namespace putgd::test;

// Never run: only its list of functions matters.
class Sample : public QObject {
 Q_OBJECT
private slots:
 void initTestCase() {}
 void init() {}
 void first_data() {}
 void first() {}
 void second() {}
 void third() {}
 void fourth() {}
 void fifth() {}
 void cleanup() {}
 void cleanupTestCase() {}
public slots:
 void notATest() {}
};

class PartsContract : public QObject {
 Q_OBJECT
private slots:
 void onlyTestFunctionsAreShared() {
  QCOMPARE(testFunctions(Sample::staticMetaObject), QStringList({"first", "second", "third", "fourth", "fifth"}));
 }
 void everyFunctionIsInExactlyOnePart() {
  const auto all = testFunctions(Sample::staticMetaObject);
  for (int count = 1; count <= all.size(); ++count) {
   QStringList seen;
   for (int index = 1; index <= count; ++index) {
    const auto mine = partFunctions(all, QString("%1/%2").arg(index).arg(count));
    QVERIFY(mine && !mine->isEmpty());
    seen += *mine;
   }
   seen.sort();
   auto expected = all;
   expected.sort();
   QCOMPARE(seen, expected);
  }
 }
 void aPartWithoutFunctionsIsRefused() {
  const auto all = testFunctions(Sample::staticMetaObject);
  for (const auto* part : {"", "1", "0/2", "3/2", "6/6", "1/0", "1/2/3", "a/b", " 1/2"}) QVERIFY2(!partFunctions(all, part), part);
 }
};
QTEST_APPLESS_MAIN(PartsContract)
#include "test_parts.moc"
