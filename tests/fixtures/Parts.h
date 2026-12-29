#pragma once
// Splits a long QtTest program over several CTest tests that run side by side.
// Write PUTGD_TEST_MAIN_IN_PARTS(TestClass) instead of QTEST_MAIN and register it
// with putgd_add_test_parts() (cmake/TestParts.cmake). With PUTGD_TEST_PART=2/3 the
// program runs every third test function, starting with the second. The parts
// together therefore run every function once, new ones included. Started by hand
// without the variable, the program runs everything as usual.
#include <QByteArray>
#include <QMetaMethod>
#include <QRegularExpression>
#include <QStringList>
#include <QTest>
#include <optional>

namespace putgd::test {

// The test functions QTest would run, in its order.
inline QStringList testFunctions(const QMetaObject& type) {
 static const QList<QByteArray> special{"initTestCase", "cleanupTestCase", "init", "cleanup"};
 QStringList names;
 for (int i = 0; i < type.methodCount(); ++i) {
  const auto method = type.method(i);
  const auto name = method.name();
  if (method.access() == QMetaMethod::Private && method.methodType() == QMetaMethod::Slot && method.parameterCount() == 0
      && method.returnType() == QMetaType::Void && !name.endsWith("_data") && !special.contains(name))
   names.append(QString::fromLatin1(name));
 }
 return names;
}

// The functions of part "I/N"; nothing for a malformed part or one without any function.
inline std::optional<QStringList> partFunctions(const QStringList& functions, const QString& part) {
 static const QRegularExpression form(QStringLiteral("^([1-9][0-9]?)/([1-9][0-9]?)$"));
 const auto match = form.match(part);
 const int index = match.captured(1).toInt(), count = match.captured(2).toInt();
 if (!match.hasMatch() || index > count || index > functions.size()) return {};
 QStringList mine;
 for (qsizetype i = index - 1; i < functions.size(); i += count) mine.append(functions[i]);
 return mine;
}

inline int runInParts(QObject& test, QStringList arguments) {
 const auto part = qEnvironmentVariable("PUTGD_TEST_PART");
 qunsetenv("PUTGD_TEST_PART");
 if (!part.isEmpty()) {
  const auto mine = partFunctions(testFunctions(*test.metaObject()), part);
  // Without names QTest would run everything, so a wrong part has to fail.
  if (!mine) {
   qCritical("PUTGD_TEST_PART=%s selects no test function", qPrintable(part));
   return 1;
  }
  arguments += *mine;
 }
 return QTest::qExec(&test, arguments);
}

} // namespace putgd::test

// QTEST_MAIN for a widget test, with parts.
#define PUTGD_TEST_MAIN_IN_PARTS(TestClass) \
 int main(int argc, char** argv) { \
  QApplication app(argc, argv); \
  app.setAttribute(Qt::AA_Use96Dpi, true); \
  TestClass test; \
  QTEST_SET_MAIN_SOURCE_PATH \
  return ::putgd::test::runInParts(test, app.arguments()); \
 }
