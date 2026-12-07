/*
 *  This file is part of the caQtDM Framework, developed at the Paul Scherrer Institut,
 *  Villigen, Switzerland
 *
 *  The caQtDM Framework is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  The caQtDM Framework is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with the caQtDM Framework.  If not, see <http://www.gnu.org/licenses/>.
 *
 *  Copyright (c) 2026
 *
 *  Author:
 *    Julian Houba
 *  Contact details:
 *    julian.houba@psi.ch
 */

#include "tst_cascript.h"
#include "cascript.h"
#include "cascriptdialog.h"
#include "cascripteditordialog.h"
#include "cascripttaskmenu.h"
#include "fakeformwindow.h"

#include <QApplication>
#include <QDialogButtonBox>
#include <QMenu>
#include <QPlainTextEdit>
#include <QLabel>
#include <QJsonDocument>
#include <QFile>
#include <QElapsedTimer>
#include <QFormBuilder>
#include <QMetaProperty>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QThread>
#include <QTimeZone>
#include <QTableWidget>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>
#include <memory>

namespace {
class ScriptFormBuilder : public QFormBuilder
{
protected:
    DomProperty *createProperty(QObject *object, const QString &name, const QVariant &value) override
    {
        const int index = object->metaObject()->indexOfProperty(name.toUtf8().constData());
        if (index >= 0 && object->metaObject()->property(index).isEnumType()) {
            // Older QFormBuilder versions only serialize enums carried by integer variants.
            return QFormBuilder::createProperty(object, name, QVariant(value.toInt()));
        }
        return QFormBuilder::createProperty(object, name, value);
    }

    QWidget *createWidget(const QString &widgetName, QWidget *parent, const QString &name) override
    {
        if (widgetName == QStringLiteral("caScript")) {
            caScript *widget = new caScript(parent);
            widget->setObjectName(name);
            return widget;
        }
        return QFormBuilder::createWidget(widgetName, parent, name);
    }
};
}

void TestCaScript::scriptPropertyIsInitiallyEmptyAndWritable()
{
    caScript widget;
    const int index = widget.metaObject()->indexOfProperty("script");
    QVERIFY(index >= 0);

    const QMetaProperty property = widget.metaObject()->property(index);
    QCOMPARE(property.userType(), int(QMetaType::QString));
    QVERIFY(property.isReadable());
    QVERIFY(property.isWritable());
    QCOMPARE(property.read(&widget).toString(), QString());

    const QString script = QStringLiteral("// Grüezi\noutputs.result.value = 42;\n");
    QVERIFY(property.write(&widget, script));
    QCOMPARE(property.read(&widget).toString(), script);
}

void TestCaScript::duplicateInputAliasesAreRejected()
{
    const QStringList errors = caScript::validateInputChannels({
        {QStringLiteral("epics3://PACMAN:PACMAN_USER_SCORE"), QStringLiteral("score")},
        {QStringLiteral("internal://scriptFactor"), QStringLiteral("score")}
    });

    QCOMPARE(errors.size(), 1);
    QVERIFY(errors.first().contains(QStringLiteral("score")));
}

void TestCaScript::distinctInputAliasesAreAccepted()
{
    const QStringList errors = caScript::validateInputChannels({
        {QStringLiteral("epics3://PACMAN:PACMAN_USER_SCORE"), QStringLiteral("score")},
        {QStringLiteral("internal://scriptFactor"), QStringLiteral("factor")}
    });

    QVERIFY(errors.isEmpty());
}

void TestCaScript::inputAliasCollidingWithChannelNameIsRejected()
{
    const QStringList errors = caScript::validateInputChannels({
        {QStringLiteral("internal://scriptFactor"), QString()},
        {QStringLiteral("epics3://PACMAN:PACMAN_USER_SCORE"), QStringLiteral("internal://scriptFactor")}
    });

    QCOMPARE(errors.size(), 1);
    QVERIFY(errors.first().contains(QStringLiteral("internal://scriptFactor")));
}

void TestCaScript::emptyInputChannelWithAliasIsRejected()
{
    const QStringList errors = caScript::validateInputChannels({
        {QString(), QStringLiteral("score")}
    });

    QCOMPARE(errors.size(), 1);
    QVERIFY(errors.first().contains(QStringLiteral("score")));
}

void TestCaScript::inputConfigurationErrorsReflectCurrentInputs()
{
    caScript widget;
    widget.setInputChannels({
        {QStringLiteral("epics3://PACMAN:PACMAN_USER_SCORE"), QStringLiteral("score")},
        {QStringLiteral("internal://scriptFactor"), QStringLiteral("score")}
    });

    const QStringList errors = widget.inputConfigurationErrors();
    QCOMPARE(errors.size(), 1);
    QVERIFY(errors.first().contains(QStringLiteral("score")));

    QSignalSpy diagnostics(&widget, &caScript::scriptError);
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(!finished.first().first().toBool());
    QCOMPARE(diagnostics.count(), 1);
    QVERIFY(diagnostics.first().first().toString().contains("score"));

    widget.setInputChannels({
        {QStringLiteral("epics3://PACMAN:PACMAN_USER_SCORE"), QStringLiteral("score")},
        {QStringLiteral("internal://scriptFactor"), QStringLiteral("factor")}
    });

    QVERIFY(widget.inputConfigurationErrors().isEmpty());
}

void TestCaScript::invalidInputJsonPreservesInputsAndCanBeCorrected()
{
    caScript widget;
    widget.setInputChannels({
        {QStringLiteral("internal://scriptFactor"), QStringLiteral("factor")}
    });
    const QString previousJson = widget.getChannels();

    widget.setChannels(QStringLiteral("[{"));
    QVERIFY(!widget.inputConfigurationErrors().isEmpty());
    QCOMPARE(widget.getChannels(), previousJson);
    const QList<caScript::InputChannel> previousInputs = widget.getInputChannels();
    QCOMPARE(previousInputs.size(), 1);
    QCOMPARE(previousInputs.first().channel, QStringLiteral("internal://scriptFactor"));
    QCOMPARE(previousInputs.first().alias, QStringLiteral("factor"));

    widget.setChannels(QStringLiteral(
        "[{\"channel\":\"epics3://PACMAN:PACMAN_USER_SCORE\",\"alias\":\"score\"}]"));
    QVERIFY(widget.inputConfigurationErrors().isEmpty());
    const QList<caScript::InputChannel> correctedInputs = widget.getInputChannels();
    QCOMPARE(correctedInputs.size(), 1);
    QCOMPARE(correctedInputs.first().channel, QStringLiteral("epics3://PACMAN:PACMAN_USER_SCORE"));
    QCOMPARE(correctedInputs.first().alias, QStringLiteral("score"));
}

void TestCaScript::simpleScriptCompletesAsynchronously()
{
    caScript widget;
    widget.setScript(QStringLiteral(
        "const answer = 6 * 7;\n"
        "if (answer !== 42) throw new Error('Unexpected result');\n"));
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QVERIFY(finished.isValid());

    widget.executeScript();

    QCOMPARE(finished.count(), 0);
    QTRY_COMPARE(finished.count(), 1);
    const QList<QVariant> arguments = finished.first();
    QCOMPARE(arguments.size(), 1);
    QCOMPARE(arguments.first().userType(), int(QMetaType::Bool));
    QVERIFY(arguments.first().toBool());
}

void TestCaScript::runtimeErrorIsReportedAndNextRunSucceeds()
{
    caScript widget;
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QVERIFY(finished.isValid());
    widget.setScript(QStringLiteral("throw new Error('Test failure');"));

    widget.executeScript();

    QTRY_COMPARE(finished.count(), 1);
    const QList<QVariant> failed = finished.takeFirst();
    QCOMPARE(failed.size(), 1);
    QCOMPARE(failed.first().userType(), int(QMetaType::Bool));
    QVERIFY(!failed.first().toBool());

    widget.setScript(QStringLiteral("const answer = 6 * 7;"));
    widget.executeScript();

    QTRY_COMPARE(finished.count(), 1);
    const QList<QVariant> succeeded = finished.first();
    QCOMPARE(succeeded.size(), 1);
    QCOMPARE(succeeded.first().userType(), int(QMetaType::Bool));
    QVERIFY(succeeded.first().toBool());
}

void TestCaScript::thrownStringIsReportedAsFailure()
{
    caScript widget;
    widget.setScript(QStringLiteral("throw 'Fehler';"));
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QVERIFY(finished.isValid());

    widget.executeScript();

    QTRY_COMPARE(finished.count(), 1);
    const QList<QVariant> arguments = finished.first();
    QCOMPARE(arguments.size(), 1);
    QCOMPARE(arguments.first().userType(), int(QMetaType::Bool));
    QVERIFY(!arguments.first().toBool());
}

void TestCaScript::scriptExecutionKeepsGuiEventLoopResponsive()
{
    caScript widget;
    widget.setScript(QStringLiteral(
        "const end = Date.now() + 400;\n"
        "while (Date.now() < end) {}\n"));
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QVERIFY(finished.isValid());

    bool timerFired = false;
    bool timerFiredBeforeCompletion = false;
    QTimer timer;
    timer.setSingleShot(true);
    connect(&timer, &QTimer::timeout, &widget, [&]() {
        timerFired = true;
        timerFiredBeforeCompletion = finished.isEmpty();
    });

    QElapsedTimer elapsed;
    elapsed.start();
    timer.start(20);
    widget.executeScript();
    QVERIFY2(elapsed.elapsed() < 300, "Starting the script blocked the GUI thread.");

    QTRY_VERIFY(timerFired);
    QVERIFY(timerFiredBeforeCompletion);
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.first().first().toBool());
}

void TestCaScript::scriptAndInputsSurviveUiFileRoundTrip()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QFile file(directory.filePath(QStringLiteral("cascript.ui")));

    QWidget panel;
    panel.setObjectName(QStringLiteral("panel"));
    QVBoxLayout *layout = new QVBoxLayout(&panel);
    caScript *scriptWidget = new caScript(&panel);
    scriptWidget->setObjectName(QStringLiteral("scriptWidget"));
    layout->addWidget(scriptWidget);
    const QString script = QStringLiteral("// Grüezi <>&\noutputs.result.value = inputs.score.value;\n");
    scriptWidget->setScript(script);
    scriptWidget->setDisplayMode(caScript::Diagnostics);
    scriptWidget->setExecutionMode(caScript::DataDriven);
    scriptWidget->setTriggerMode(caScript::SelectedInput);
    scriptWidget->setTriggerInput(QStringLiteral("score"));
    scriptWidget->setTriggerInterval(250);
    const QList<caScript::InputChannel> inputs = {
        {QStringLiteral("epics3://PACMAN:PACMAN_USER_SCORE"), QStringLiteral("score")},
        {QStringLiteral("internal://scriptFactor"), QString()}
    };
    scriptWidget->setInputChannels(inputs);
    scriptWidget->setOutputChannels({{QStringLiteral("internal://scriptResult"), QStringLiteral("result")}});

    ScriptFormBuilder builder;
    builder.clearPluginPaths();
    QVERIFY(file.open(QIODevice::WriteOnly));
    builder.save(&file, &panel);
    QVERIFY(file.flush());
    QVERIFY(file.size() > 0);
    file.close();

    QVERIFY(file.open(QIODevice::ReadOnly));
    const QByteArray savedUi = file.readAll();
    QVERIFY2(savedUi.contains("name=\"executionMode\""), "Execution mode was omitted while saving the UI.");
    QVERIFY2(savedUi.contains("name=\"triggerMode\""), "Trigger mode was omitted while saving the UI.");
    QVERIFY(file.seek(0));
    std::unique_ptr<QWidget> restoredPanel(builder.load(&file));
    QVERIFY(restoredPanel != nullptr);
    caScript *restored = restoredPanel->findChild<caScript *>(QStringLiteral("scriptWidget"));
    QVERIFY(restored != nullptr);
    QCOMPARE(restored->getScript(), script);
    QCOMPARE(restored->getDisplayMode(), caScript::Diagnostics);
    QCOMPARE(restored->getExecutionMode(), caScript::DataDriven);
    QCOMPARE(restored->getTriggerMode(), caScript::SelectedInput);
    QCOMPARE(restored->getTriggerInput(), QStringLiteral("score"));
    QCOMPARE(restored->getTriggerInterval(), 250);
    QCOMPARE(restored->getOutputChannelsJson(), scriptWidget->getOutputChannelsJson());
    const QList<caScript::InputChannel> restoredInputs = restored->getInputChannels();
    QCOMPARE(restoredInputs.size(), inputs.size());
    for (int i = 0; i < inputs.size(); ++i) {
        QCOMPARE(restoredInputs.at(i).channel, inputs.at(i).channel);
        QCOMPARE(restoredInputs.at(i).alias, inputs.at(i).alias);
    }
    QVERIFY(restored->inputConfigurationErrors().isEmpty());
}

void TestCaScript::latin1DecodingPreservesInputSnapshot()
{
    caScript widget;
    widget.setInputChannels({
        {QStringLiteral("internal://text"), QStringLiteral("text")}
    });
    widget.updateInputValue(0, QStringLiteral("Gr\uFFFDezi"));
    widget.updateInputRawBytes(0, QByteArray::fromHex("4772fc657a69"));
    widget.setScript(QStringLiteral(
        "const text = inputs.text;\n"
        "const before = Array.from(text.rawBytes);\n"
        "if (text.fromLatin1() !== 'Grüezi') throw new Error('Incorrect Latin-1 decoding');\n"
        "if (text.value !== 'Gr\\uFFFDezi') throw new Error('Changed standard value');\n"
        "if (text.rawBytes.length !== before.length) throw new Error('Changed byte count');\n"
        "for (let i = 0; i < before.length; ++i) {\n"
        "    if (text.rawBytes[i] !== before[i]) throw new Error('Changed raw byte');\n"
        "}"));

    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QVERIFY(finished.isValid());
    widget.executeScript();

    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.first().first().toBool());
}

void TestCaScript::utf8DecodingPreservesInputSnapshot()
{
    caScript widget;
    widget.setInputChannels({
        {QStringLiteral("internal://text"), QStringLiteral("text")}
    });
    widget.updateInputValue(0, QStringLiteral("Grüezi"));
    widget.updateInputRawBytes(0, QByteArray::fromHex("4772c3bc657a69"));
    widget.setScript(QStringLiteral(
        "const text = inputs.text;\n"
        "const before = Array.from(text.rawBytes);\n"
        "if (text.fromUtf8() !== 'Grüezi') throw new Error('Incorrect UTF-8 decoding');\n"
        "if (text.value !== 'Grüezi') throw new Error('Changed standard value');\n"
        "if (text.rawBytes.length !== before.length) throw new Error('Changed byte count');\n"
        "for (let i = 0; i < before.length; ++i) {\n"
        "    if (text.rawBytes[i] !== before[i]) throw new Error('Changed raw byte');\n"
        "}"));

    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QVERIFY(finished.isValid());
    widget.executeScript();

    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.first().first().toBool());
}

void TestCaScript::inputReconfigurationClearsSnapshot()
{
    caScript widget;
    widget.setInputChannels({{QStringLiteral("internal://old"), QStringLiteral("sample")}});
    widget.updateInputValue(0, 1);
    widget.updateInputRawBytes(0, QByteArray("old"));
    widget.updateInputMetadata(0, {
        {QStringLiteral("fieldtype"), int(caScript::Enum)},
        {QStringLiteral("label"), QStringLiteral("ON")},
        {QStringLiteral("enumStrings"), QStringList({QStringLiteral("OFF"), QStringLiteral("ON")})}
    });
    widget.setInputChannels({{QStringLiteral("internal://new"), QStringLiteral("sample")}});
    widget.setScript(QStringLiteral(
        "if (Object.keys(inputs.sample).length !== 0) throw new Error('Stale input snapshot');"));

    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QVERIFY(finished.isValid());
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.first().first().toBool());
}

void TestCaScript::outputsAreResetBetweenRuns()
{
    caScript widget;
    widget.setOutputChannels({{QStringLiteral("internal://result"), QStringLiteral("result")}});
    widget.setScript(QStringLiteral("outputs.result.value = 42;"));
    QSignalSpy values(&widget, &caScript::outputValuesReady);
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.first().first().toBool());
    QCOMPARE(values.count(), 1);
    QCOMPARE(values.first().first().toMap().value(QStringLiteral("result")).toInt(), 42);

    widget.setScript(QStringLiteral("if ('value' in outputs.result) throw new Error('Stale output');"));
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 2);
    QVERIFY(finished.last().first().toBool());
    QCOMPARE(values.count(), 1);
}

void TestCaScript::scriptBindingsSurviveModifiedGlobals()
{
    caScript widget;
    widget.setInputChannels({{"source", "__proto__"}});
    widget.setOutputChannels({{"internal://target", "__proto__"}});
    widget.updateInputValue(0, 41);
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QSignalSpy outputs(&widget, &caScript::outputValuesReady);
    widget.setScript("this.saved = inputs['__proto__'].value;"
                     "Object.create = null; Object.prototype.hasOwnProperty = null;"
                     "outputs['__proto__'].value = this.saved;");
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.last().first().toBool());
    QCOMPARE(outputs.count(), 1);
    QCOMPARE(outputs.last().first().toMap().value("__proto__").toInt(), 41);

    widget.setScript("outputs['__proto__'].value = this.saved + inputs['__proto__'].convert(EpicsType.Long) - 40;");
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 2);
    QVERIFY(finished.last().first().toBool());
    QCOMPARE(outputs.count(), 2);
    QCOMPARE(outputs.last().first().toMap().value("__proto__").toInt(), 42);
}

void TestCaScript::malformedOutputAssignments_data()
{
    QTest::addColumn<QString>("source");
    QTest::addColumn<QString>("rejectedKey");
    QTest::addColumn<QString>("assignment");
    QTest::addColumn<bool>("writesValue");
    QTest::newRow("direct") << QStringLiteral("outputs.scaled = 42;") << QStringLiteral("scaled")
                            << QStringLiteral("outputs[\"scaled\"].value") << false;
    QTest::newRow("null") << QStringLiteral("outputs.scaled = null;") << QStringLiteral("scaled")
                          << QStringLiteral("outputs[\"scaled\"].value") << false;
    QTest::newRow("undefined") << QStringLiteral("outputs.scaled = undefined;") << QStringLiteral("scaled")
                               << QStringLiteral("outputs[\"scaled\"].value") << false;
    QTest::newRow("object-without-value") << QStringLiteral("outputs.scaled = {};") << QStringLiteral("scaled")
                                          << QStringLiteral("outputs[\"scaled\"].value") << false;
    QTest::newRow("untouched") << QStringLiteral("void outputs.scaled;") << QString() << QString() << false;
    QTest::newRow("replacement") << QStringLiteral("outputs.scaled = {value: 42};")
                                 << QString() << QString() << true;
    QTest::newRow("corrected") << QStringLiteral("outputs.scaled = 1; outputs.scaled = {value: 42};")
                               << QString() << QString() << true;
    QTest::newRow("macro-spellings") << QStringLiteral(
        "outputs['internal://resolved'] = 1; outputs['internal://$(TARGET)'] = 2;")
        << QStringLiteral("internal://resolved") << QStringLiteral("outputs[\"internal://$(TARGET)\"].value") << false;
}

void TestCaScript::malformedOutputAssignments()
{
    QFETCH(QString, source);
    QFETCH(QString, rejectedKey);
    QFETCH(QString, assignment);
    QFETCH(bool, writesValue);
    caScript widget;
    widget.setOutputChannels({{"internal://result", "scaled"}, {"internal://$(TARGET)", {}}});
    widget.freezeChannelBindings({"internal://result", "internal://resolved"});
    widget.setScript(source);
    QSignalSpy outputs(&widget, &caScript::outputValuesReady);
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.first().first().toBool());
    QCOMPARE(outputs.count(), writesValue || !rejectedKey.isEmpty() ? 1 : 0);
    if (outputs.isEmpty()) return;

    const QVariantMap values = outputs.first().at(0).toMap();
    const QVariantMap rejections = outputs.first().at(1).toMap();
    if (writesValue) {
        QCOMPARE(values.size(), 1);
        QCOMPARE(values.value("scaled").toInt(), 42);
        QVERIFY(rejections.isEmpty());
    } else {
        QVERIFY(values.isEmpty());
        QCOMPARE(rejections.size(), 1);
        QVERIFY(rejections.value(rejectedKey).toString().contains(assignment));
    }
}

void TestCaScript::failedScriptDiscardsOutputs_data()
{
    QTest::addColumn<QString>("script");
    QTest::newRow("error") << QStringLiteral("outputs.result.value = 42; throw new Error('Failed');");
    QTest::newRow("primitive") << QStringLiteral("outputs.result.value = 42; throw 'Failed';");
    QTest::newRow("syntax") << QStringLiteral("outputs.result.value = 42; const = ;");
    QTest::newRow("getter") << QStringLiteral(
        "Object.defineProperty(outputs.result, 'value', {get() { throw new Error('Failed'); }});");
    QTest::newRow("malformed-before-error") << QStringLiteral("outputs.result = 42; throw new Error('Failed');");
    QTest::newRow("malformed-before-timeout") << QStringLiteral("outputs.result = 42; while (true) {}");
}

void TestCaScript::failedScriptDiscardsOutputs()
{
    QFETCH(QString, script);
    caScript widget;
    widget.setOutputChannels({{QStringLiteral("internal://result"), QStringLiteral("result")}});
    widget.setScript(script);
    QSignalSpy values(&widget, &caScript::outputValuesReady);
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(!finished.first().first().toBool());
    QCOMPARE(values.count(), 0);
}

void TestCaScript::invalidOutputJsonPreservesConfiguration()
{
    caScript widget;
    widget.setOutputChannels({{QStringLiteral("internal://result"), QStringLiteral("result")}});
    const QString original = widget.getOutputChannelsJson();
    widget.setOutputChannelsJson(QStringLiteral("[{\"channel\": 42}]"));
    QCOMPARE(widget.getOutputChannelsJson(), original);
    QVERIFY(!widget.outputConfigurationErrors().isEmpty());
    widget.setOutputChannelsJson(original);
    QVERIFY(widget.outputConfigurationErrors().isEmpty());
    widget.setOutputChannels({{QStringLiteral("internal://one"), QStringLiteral("same")},
                              {QStringLiteral("internal://two"), QStringLiteral("same")}});
    QVERIFY(!widget.outputConfigurationErrors().isEmpty());
}

void TestCaScript::explicitScalarConversions_data()
{
    QTest::addColumn<QVariant>("value");
    QTest::addColumn<QString>("target");
    QTest::addColumn<QVariant>("expected");
    QTest::newRow("positive-half") << QVariant(3.5) << QStringLiteral("Short") << QVariant(4.0);
    QTest::newRow("negative-half") << QVariant(-3.5) << QStringLiteral("Long") << QVariant(-4.0);
    QTest::newRow("zero") << QVariant(0) << QStringLiteral("Short") << QVariant(0.0);
    QTest::newRow("short-min") << QVariant(-32768) << QStringLiteral("Short") << QVariant(-32768.0);
    QTest::newRow("short-max") << QVariant(32767) << QStringLiteral("Short") << QVariant(32767.0);
    QTest::newRow("long-min") << QVariant(-2147483648.0) << QStringLiteral("Long") << QVariant(-2147483648.0);
    QTest::newRow("long-max") << QVariant(2147483647.0) << QStringLiteral("Long") << QVariant(2147483647.0);
    QTest::newRow("char") << QVariant(65) << QStringLiteral("Char") << QVariant(65.0);
    QTest::newRow("enum") << QVariant(2) << QStringLiteral("Enum") << QVariant(2.0);
    QTest::newRow("float") << QVariant(0.1) << QStringLiteral("Float") << QVariant(double(float(0.1)));
    QTest::newRow("double") << QVariant(QStringLiteral("3.75")) << QStringLiteral("Double") << QVariant(3.75);
    QTest::newRow("numeric-string") << QVariant(QStringLiteral("-3.5")) << QStringLiteral("Short") << QVariant(-4.0);
    QTest::newRow("number-as-string") << QVariant(3.75) << QStringLiteral("String") << QVariant(QStringLiteral("3.75"));
    QTest::newRow("string") << QVariant(QStringLiteral("Grüezi")) << QStringLiteral("String") << QVariant(QStringLiteral("Grüezi"));
    QTest::newRow("empty-string") << QVariant(QString()) << QStringLiteral("String") << QVariant(QString());
    QTest::newRow("short-overflow") << QVariant(32767.5) << QStringLiteral("Short") << QVariant();
    QTest::newRow("long-overflow") << QVariant(2147483648.0) << QStringLiteral("Long") << QVariant();
    QTest::newRow("char-negative") << QVariant(-1) << QStringLiteral("Char") << QVariant();
    QTest::newRow("char-overflow") << QVariant(256) << QStringLiteral("Char") << QVariant();
    QTest::newRow("enum-overflow") << QVariant(65536) << QStringLiteral("Enum") << QVariant();
    QTest::newRow("float-overflow") << QVariant(1e100) << QStringLiteral("Float") << QVariant();
    QTest::newRow("invalid-text") << QVariant(QStringLiteral("not a number")) << QStringLiteral("Double") << QVariant();
    QTest::newRow("nan-integer") << QVariant(qQNaN()) << QStringLiteral("Long") << QVariant();
    QTest::newRow("infinity-integer") << QVariant(qInf()) << QStringLiteral("Long") << QVariant();
    QTest::newRow("unknown-type") << QVariant(42) << QStringLiteral("Missing") << QVariant();
}

void TestCaScript::explicitScalarConversions()
{
    QFETCH(QVariant, value);
    QFETCH(QString, target);
    QFETCH(QVariant, expected);
    caScript widget;
    widget.setInputChannels({{QStringLiteral("internal://sample"), QStringLiteral("sample")}});
    widget.setOutputChannels({{QStringLiteral("internal://result"), QStringLiteral("result")}});
    widget.updateInputValue(0, value);
    widget.setScript(QStringLiteral(
        "outputs.result.value = 99;\n"
        "outputs.result.value = inputs.sample.convert(EpicsType.%1);").arg(target));
    QSignalSpy values(&widget, &caScript::outputValuesReady);
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QCOMPARE(finished.first().first().toBool(), expected.isValid());
    QCOMPARE(values.count(), expected.isValid() ? 1 : 0);
    if (!expected.isValid()) return;
    const QVariant actual = values.first().first().toMap().value(QStringLiteral("result"));
    QCOMPARE(actual.userType() == QMetaType::QString, expected.userType() == QMetaType::QString);
    if (expected.userType() == QMetaType::QString) QCOMPARE(actual.toString(), expected.toString());
    else QCOMPARE(actual.toDouble(), expected.toDouble());
}

void TestCaScript::conversionsPreserveInputSnapshot()
{
    caScript widget;
    widget.setInputChannels({{QStringLiteral("internal://text"), QStringLiteral("text")}});
    widget.updateInputValue(0, QStringLiteral("3.5"));
    widget.updateInputRawBytes(0, QByteArray("3.5"));
    widget.setScript(QStringLiteral(
        "const channel = inputs.text;\n"
        "if (channel.convert(EpicsType.Short) !== 4) throw new Error('Incorrect integer');\n"
        "if (channel.convert(EpicsType.Double) !== 3.5) throw new Error('Incorrect number');\n"
        "if (channel.value !== '3.5') throw new Error('Changed input');\n"
        "if (channel.rawBytes.length !== 3 || channel.rawBytes[0] !== 51\n"
        "    || channel.rawBytes[1] !== 46 || channel.rawBytes[2] !== 53)\n"
        "    throw new Error('Changed bytes');"));
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.first().first().toBool());
}

void TestCaScript::numericWaveformSnapshotSurvivesUpdateAndDisconnect()
{
    caScript widget;
    widget.setInputChannels({{"source", "sample"}});
    widget.setScript(QStringLiteral(
        "const expected = this.previous ? 3.5 : 1.25;"
        "if (!Array.isArray(inputs.sample.value) || inputs.sample.value[0] !== expected)"
        "    throw Error('Wrong snapshot');"
        "if (inputs.sample.connected === Boolean(this.previous)) throw Error('Wrong connection');"
        "inputs.sample.rawBytes.fill(0); this.previous = true;"));
    const double first[] = {1.25, 2.5};
    const double second[] = {3.5, 4.5};
    const QVariantMap metadata{{"connected", true}, {"fieldtype", int(caScript::Double)}, {"valueCount", 2}};
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.updateNumericInputSample(0, metadata, QByteArray(reinterpret_cast<const char *>(first), sizeof(first)));
    widget.executeScript();
    widget.updateNumericInputSample(0, metadata, QByteArray(reinterpret_cast<const char *>(second), sizeof(second)));
    widget.updateInputSample(0, {{"connected", false}, {"fieldtype", int(caScript::Char)}}, QVariant());
    QTRY_COMPARE(finished.size(), 1);
    QVERIFY(finished.last().first().toBool());

    widget.executeScript();
    QTRY_COMPARE(finished.size(), 2);
    QVERIFY(finished.last().first().toBool());
}

void TestCaScript::numericWaveformMaterializesOnDemand()
{
    caScript widget;
    widget.setInputChannels({{"source", "sample"}});
    const double first[] = {1.25, 2.5, 3.75, 4.5};
    const double second[] = {5, 6, 7, 8};
    const QVariantMap metadata{{"connected", true}, {"fieldtype", int(caScript::Double)}, {"valueCount", 4},
                               {"dimCount", 2}, {"dim", QVariantList{2, 2}}};
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.updateNumericInputSample(0, metadata, QByteArray(reinterpret_cast<const char *>(first), sizeof(first)));
    widget.setScript(QStringLiteral(
        "const sample = inputs.sample;"
        "if (!('value' in sample) || sample.valueCount !== 4) throw Error('Missing metadata');"
        "sample.rawBytes.fill(0); this.saved = sample;"));
    widget.executeScript();
    QTRY_COMPARE(finished.size(), 1);
    QVERIFY(finished.last().first().toBool());

    widget.updateNumericInputSample(0, metadata, QByteArray(reinterpret_cast<const char *>(second), sizeof(second)));
    widget.updateInputSample(0, {{"connected", false}}, QVariant());
    widget.setScript(QStringLiteral(
        "const desc = Object.getOwnPropertyDescriptor(this.saved, 'value');"
        "const matrix = this.saved.value;"
        "if (desc.value !== matrix || !desc.enumerable || !desc.writable || !desc.configurable)"
        "    throw Error('Wrong descriptor');"
        "if (!Array.isArray(matrix) || !Array.isArray(matrix[0]) || matrix[0][0] !== 1.25 || matrix[1][1] !== 4.5)"
        "    throw Error('Wrong matrix snapshot');"
        "matrix[0][0] = 99;"
        "if (this.saved.value !== matrix || this.saved.value[0][0] !== 99) throw Error('Array rebuilt');"
        "if (inputs.sample.connected !== false || inputs.sample.value[0][0] !== 5) throw Error('Wrong current sample');"
        "const sample = inputs.sample; delete sample.value;"
        "if ('value' in sample || sample.value !== undefined) throw Error('Value restored after deletion');"
        "sample.value = [12]; if (sample.value[0] !== 12) throw Error('Value assignment lost');"));
    widget.executeScript();
    QTRY_COMPARE(finished.size(), 2);
    QVERIFY(finished.last().first().toBool());

    widget.setScript(QStringLiteral(
        "inputs.sample.value = [17];"
        "if (inputs.sample.value[0] !== 17) throw Error('Overwritten value restored');"));
    widget.executeScript();
    QTRY_COMPARE(finished.size(), 3);
    QVERIFY(finished.last().first().toBool());
}

void TestCaScript::malformedNumericSnapshotFailsBeforeScript()
{
    caScript widget;
    widget.setInputChannels({{"source", "sample"}});
    widget.updateNumericInputSample(0, {{"connected", true}, {"fieldtype", int(caScript::Double)}, {"valueCount", 2}},
                                    QByteArray(sizeof(double), '\0'));
    widget.setScript(QStringLiteral("console.log(inputs.sample.valueCount);"));
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QSignalSpy info(&widget, &caScript::scriptInfo);
    QSignalSpy error(&widget, &caScript::scriptError);
    widget.executeScript();
    QTRY_COMPARE(finished.size(), 1);
    QVERIFY(!finished.last().first().toBool());
    QVERIFY(info.isEmpty());
    QCOMPARE(error.size(), 1);
    QVERIFY(error.first().first().toString().contains(QStringLiteral("Cannot prepare numeric input sample")));
}

void TestCaScript::numericWaveformMaterializationCanTimeOut()
{
    caScript widget;
    widget.setInputChannels({{"source", "sample"}});
    widget.setOutputChannels({{"internal://target", "result"}});
    widget.updateNumericInputSample(0, {{"connected", true}, {"fieldtype", int(caScript::Double)}, {"valueCount", 2}},
                                    QByteArray(2 * sizeof(double), '\0'));
    widget.setScript(QStringLiteral(
        "if (typeof Proxy !== 'function') return;"
        "outputs.result.value = 7;"
        "Object.defineProperty(Array.prototype, '0', {configurable: true, set: function() {"
        "    delete Array.prototype[0]; console.log('materializing'); while (true) {}"
        "}});"
        "void inputs.sample.value;"));
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QSignalSpy outputs(&widget, &caScript::outputValuesReady);
    QSignalSpy info(&widget, &caScript::scriptInfo);
    widget.executeScript();
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 2500);
    QVERIFY(!finished.last().first().toBool());
    QCOMPARE(info.size(), 1);
    QCOMPARE(info.first().first().toString(), QStringLiteral("materializing"));
    QVERIFY(outputs.isEmpty());
    widget.setScript(QStringLiteral("outputs.result.value = inputs.sample.value.length;"));
    widget.executeScript();
    QTRY_COMPARE(finished.size(), 2);
    QVERIFY(finished.last().first().toBool());
    QCOMPARE(outputs.size(), 1);
}

void TestCaScript::waveformSnapshotUsesJavaScriptArray()
{
    caScript widget;
    widget.setInputChannels({{QStringLiteral("internal://samples"), QStringLiteral("samples")}});
    widget.updateInputValue(0, QVariantList{-2, 0, 3.75});
    widget.updateInputMetadata(0, {{QStringLiteral("dim"), QVariantList{0, 0}},
                                  {QStringLiteral("enumStrings"), QStringList{"OFF", "ON"}}});
    widget.setScript(QStringLiteral(
        "const values = inputs.samples.value;\n"
        "if (!Array.isArray(values) || values.length !== 3 || values[2] !== 3.75)\n"
        "    throw new Error('Incorrect JavaScript array');\n"
        "if (!Array.isArray(inputs.samples.dim) || inputs.samples.dim.length !== 2\n"
        "    || !Array.isArray(inputs.samples.enumStrings) || inputs.samples.enumStrings[1] !== 'ON')\n"
        "    throw new Error('Incorrect metadata arrays');"));
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.first().first().toBool());
}

void TestCaScript::scriptEditorOpensFromPreferredTaskAction()
{
    caScript widget;
    const QString original = QStringLiteral("// Grüezi\nreturn inputs.sample.value;\n");
    widget.setScript(original);
    CaScriptTaskMenu menu(&widget, &widget);
    const auto actions = menu.taskActions();
    QCOMPARE(actions.size(), 3);
    QCOMPARE(menu.preferredEditAction(), actions.first());

    bool opened = false;
    QString initial;
    QTimer::singleShot(0, &menu, [&]() {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog) return;
        if (auto *editor = dialog->findChild<QPlainTextEdit *>(QStringLiteral("scriptEditor"))) {
            opened = true;
            initial = editor->toPlainText();
            editor->setPlainText(QStringLiteral("return 0;"));
        }
        dialog->reject();
    });
    actions.first()->trigger();
    QVERIFY(opened);
    QCOMPARE(initial, original);
    QCOMPARE(widget.getScript(), original);
}

void TestCaScript::scriptEditorChecksSyntaxLiveWithoutRunning()
{
    FakeFormWindow form;
    caScript widget(&form);
    widget.setScript(QStringLiteral("const broken = ;"));
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QSignalSpy outputs(&widget, &caScript::outputValuesReady);
    CaScriptEditorDialog dialog(&widget);
    auto *editor = dialog.findChild<QPlainTextEdit *>(QStringLiteral("scriptEditor"));
    auto *diagnostic = dialog.findChild<QLabel *>(QStringLiteral("scriptDiagnostic"));
    auto *check = dialog.findChild<QPushButton *>(QStringLiteral("checkScriptSyntax"));
    QVERIFY(editor);
    QVERIFY(diagnostic);
    QVERIFY(check);
    QVERIFY(!diagnostic->text().isEmpty());

    editor->setPlainText(QStringLiteral("// First line\nlet inputs = 2;"));
    QVERIFY(diagnostic->text().isEmpty());
    QTRY_COMPARE(editor->extraSelections().size(), 2);
    QCOMPARE(editor->extraSelections().first().cursor.blockNumber(), 1);
    QVERIFY(diagnostic->text().contains(QStringLiteral("Line 2")));

    editor->setPlainText(QStringLiteral("while (true) {}"));
    QVERIFY(editor->extraSelections().isEmpty());
    check->click();
    QVERIFY(diagnostic->text().contains(QStringLiteral("syntax is valid")));
    QCOMPARE(finished.count(), 0);
    QCOMPARE(outputs.count(), 0);
    QVERIFY(form.fakeCursor()->widgetProperties.isEmpty());
}

void TestCaScript::scriptEditorHighlightsParserError()
{
    caScript widget;
    widget.setScript(QStringLiteral("// 🌍\nconst café = ;\n"));
    CaScriptEditorDialog dialog(&widget);
    auto *editor = dialog.findChild<QPlainTextEdit *>(QStringLiteral("scriptEditor"));
    auto *diagnostic = dialog.findChild<QLabel *>(QStringLiteral("scriptDiagnostic"));
    QVERIFY(editor);
    QVERIFY(diagnostic);
    const auto selections = editor->extraSelections();
    if (selections.isEmpty() && diagnostic->text() == QStringLiteral("SyntaxError: Parse error")) {
        QSKIP("This Qt build exposes only the public JavaScript diagnostics.");
    }
    QCOMPARE(selections.size(), 2);
    QCOMPARE(selections.first().cursor.blockNumber(), 1);
    QVERIFY(selections.first().format.boolProperty(QTextFormat::FullWidthSelection));
    QCOMPARE(selections.last().cursor.selectedText(), QStringLiteral(";"));
    QCOMPARE(selections.last().format.underlineStyle(), QTextCharFormat::WaveUnderline);
    QVERIFY(diagnostic->text().contains(QStringLiteral("Line 2, column 14")));
}

void TestCaScript::scriptEditorAndRuntimeAgreeOnExamples_data()
{
    QTest::addColumn<QString>("script");
    QTest::addColumn<bool>("validSyntax");
    QTest::addColumn<QString>("expectedError");
    QTest::addColumn<QString>("expectedLog");

    QTest::newRow("undefined-identifiers") << QStringLiteral("a\nsd\nger\nconsole.\nlog\n(a\n)\n\nreturn 11;")
        << true << QStringLiteral("ReferenceError: a is not defined") << QString();
    QTest::newRow("unreachable-multiline-call") << QStringLiteral("return 11;\nconsole.\nlog\n(a\n)")
        << true << QString() << QString();
    QTest::newRow("multiline-call") << QStringLiteral("const a = 42;\nconsole.\nlog\n(a\n)")
        << true << QString() << QStringLiteral("42");
    QTest::newRow("unicode-syntax-error") << QStringLiteral("return 11;\nafeweägwrähw$r-$äwrh-\n-\nä\nägeq q")
        << false << QStringLiteral("SyntaxError") << QString();

    // Adapted from https://github.com/denysdovhan/wtfjs#-examples for the caScript host.
    QTest::newRow("wtfjs-return-newline") << QStringLiteral("function f() { return\n{ value: 42 } }\nconsole.log(f());")
        << true << QString() << QStringLiteral("undefined");
    QTest::newRow("wtfjs-return-object") << QStringLiteral("function f() { return { value: 42 }; }\nconsole.log(f().value);")
        << true << QString() << QStringLiteral("42");
    QTest::newRow("wtfjs-arrow-block") << QStringLiteral("const f = () => { value: 42 };\nconsole.log(f());")
        << true << QString() << QStringLiteral("undefined");
    QTest::newRow("wtfjs-arrow-object") << QStringLiteral("const f = () => ({ value: 42 });\nconsole.log(f().value);")
        << true << QString() << QStringLiteral("42");
    QTest::newRow("wtfjs-lexical-arguments") << QStringLiteral("const first = () => arguments[0];\nconsole.log(first() === inputs);")
        << true << QString() << QStringLiteral("true");
    QTest::newRow("wtfjs-array-hole") << QStringLiteral("const a = [1, , 3,];\nconsole.log(a.length === 3 && !(1 in a));")
        << true << QString() << QStringLiteral("true");
    QTest::newRow("wtfjs-array-equality") << QStringLiteral("const a = [0];\nconsole.log(a == 0 && a !== 0);")
        << true << QString() << QStringLiteral("true");
    QTest::newRow("wtfjs-parse-int") << QStringLiteral("console.log(parseInt('fd!', 16));")
        << true << QString() << QStringLiteral("253");
    QTest::newRow("wtfjs-floating-point") << QStringLiteral("console.log(0.3 === (0.1 + 0.2));")
        << true << QString() << QStringLiteral("false");
}

void TestCaScript::scriptEditorAndRuntimeAgreeOnExamples()
{
    QFETCH(QString, script);
    QFETCH(bool, validSyntax);
    QFETCH(QString, expectedError);
    QFETCH(QString, expectedLog);
    caScript widget;
    widget.setScript(script);

    CaScriptEditorDialog dialog(&widget);
    const auto *diagnostic = dialog.findChild<QLabel *>(QStringLiteral("scriptDiagnostic"));
    QVERIFY(diagnostic);
    QVERIFY(!diagnostic->text().isEmpty());
    QCOMPARE(diagnostic->text() == QStringLiteral("JavaScript syntax is valid."), validSyntax);

    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QSignalSpy errors(&widget, &caScript::scriptError);
    QSignalSpy info(&widget, &caScript::scriptInfo);
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QCOMPARE(finished.first().first().toBool(), expectedError.isEmpty());
    QCOMPARE(errors.count(), expectedError.isEmpty() ? 0 : 1);
    if (!expectedError.isEmpty()) {
        const QString error = errors.first().first().toString();
        QVERIFY2(error.contains(expectedError), qPrintable(error));
    }
    QCOMPARE(info.count(), expectedLog.isEmpty() ? 0 : 1);
    if (!expectedLog.isEmpty()) QCOMPARE(info.first().first().toString(), expectedLog);
}

void TestCaScript::scriptEditorSavesOnlyTheTargetWidget()
{
    FakeFormWindow form;
    caScript target(&form);
    caScript other(&form);
    other.setScript(QStringLiteral("return 99;"));
    CaScriptEditorDialog dialog(&target);
    QSignalSpy accepted(&dialog, &QDialog::accepted);
    auto *editor = dialog.findChild<QPlainTextEdit *>(QStringLiteral("scriptEditor"));
    QVERIFY(editor);

    editor->setPlainText(QStringLiteral("return ("));
    dialog.accept();
    QCOMPARE(accepted.count(), 0);
    QVERIFY(form.fakeCursor()->widgetProperties.isEmpty());
    const QString script = QStringLiteral(
        "\toutputs.result.value = inputs.sample.value + inputs[\"internal://other\"].value;\n"
        "\treturn 'Grüezi\u00a0🌍';\n\n");
    editor->setPlainText(script);
    dialog.accept();
    QCOMPARE(accepted.count(), 1);
    const auto *cursor = form.fakeCursor();
    QCOMPARE(cursor->propertyWidget, static_cast<QWidget *>(&target));
    QVERIFY(cursor->properties.isEmpty());
    QCOMPARE(cursor->widgetProperties.size(), 1);
    QCOMPARE(cursor->widgetProperties.value(QStringLiteral("script")).toString(), script);
    QCOMPARE(other.getScript(), QStringLiteral("return 99;"));
}

void TestCaScript::scriptEditorInsertsConfiguredBindings()
{
    FakeFormWindow form;
    caScript target(&form);
    caScript other(&form);
    other.setScript(QStringLiteral("return 99;"));
    target.setScript(QStringLiteral("placeholder"));
    const QString specialAlias = QStringLiteral("rack\"\\") + QChar(0x2028) + QChar(0x2029);
    target.setInputChannels({{"internal://sample", "sample"}, {"internal://rack", specialAlias}});
    target.setOutputChannels({{"internal://scaled", "scaled"}, {"internal://$(TARGET).VAL", {}}});

    CaScriptEditorDialog dialog(&target);
    auto *editor = dialog.findChild<QPlainTextEdit *>(QStringLiteral("scriptEditor"));
    auto *input = dialog.findChild<QToolButton *>(QStringLiteral("insertScriptInput"));
    auto *output = dialog.findChild<QToolButton *>(QStringLiteral("insertScriptOutput"));
    QVERIFY(editor);
    QVERIFY(input && input->menu());
    QVERIFY(output && output->menu());
    QVERIFY(input->isEnabled());
    QVERIFY(output->isEnabled());
    const auto inputs = input->menu()->actions();
    const auto outputs = output->menu()->actions();
    QCOMPARE(inputs.size(), 2);
    QCOMPARE(outputs.size(), 2);
    QCOMPARE(inputs.first()->text(), QStringLiteral("sample (internal://sample)"));
    QCOMPARE(outputs.first()->text(), QStringLiteral("scaled (internal://scaled)"));
    QCOMPARE(outputs.last()->text(), QStringLiteral("internal://$(TARGET).VAL"));

    editor->selectAll();
    inputs.first()->trigger();
    QCOMPARE(editor->toPlainText(), QStringLiteral("inputs.sample.value"));
    editor->undo();
    QCOMPARE(editor->toPlainText(), QStringLiteral("placeholder"));
    editor->selectAll();
    outputs.first()->trigger();
    QCOMPARE(editor->toPlainText(), QStringLiteral("outputs.scaled.value"));

    editor->selectAll();
    outputs.last()->trigger();
    editor->insertPlainText(QStringLiteral(" = "));
    inputs.last()->trigger();
    const QString expected = QStringLiteral(
        R"(outputs["internal://$(TARGET).VAL"].value = inputs["rack\"\\\u2028\u2029"].value)");
    QCOMPARE(editor->toPlainText(), expected);
    QCOMPARE(target.getScript(), QStringLiteral("placeholder"));
    QVERIFY(form.fakeCursor()->widgetProperties.isEmpty());

    QSignalSpy accepted(&dialog, &QDialog::accepted);
    dialog.accept();
    QCOMPARE(accepted.count(), 1);
    QCOMPARE(form.fakeCursor()->propertyWidget, static_cast<QWidget *>(&target));
    QCOMPARE(form.fakeCursor()->widgetProperties.size(), 1);
    QCOMPARE(form.fakeCursor()->widgetProperties.value(QStringLiteral("script")).toString(), expected);
    QCOMPARE(other.getScript(), QStringLiteral("return 99;"));
}

void TestCaScript::scriptEditorDisablesEmptyBindingMenus()
{
    caScript target;
    CaScriptEditorDialog dialog(&target);
    auto *input = dialog.findChild<QToolButton *>(QStringLiteral("insertScriptInput"));
    auto *output = dialog.findChild<QToolButton *>(QStringLiteral("insertScriptOutput"));
    QVERIFY(input && input->menu());
    QVERIFY(output && output->menu());
    QVERIFY(!input->isEnabled());
    QVERIFY(!output->isEnabled());
    QVERIFY(input->menu()->actions().isEmpty());
    QVERIFY(output->menu()->actions().isEmpty());
}

void TestCaScript::channelDialogShowsConfigurationAndCancelPreservesIt_data()
{
    QTest::addColumn<QString>("property");
    QTest::newRow("inputs") << QStringLiteral("channels");
    QTest::newRow("outputs") << QStringLiteral("outputChannels");
}

void TestCaScript::channelDialogShowsConfigurationAndCancelPreservesIt()
{
    QFETCH(QString, property);
    caScript widget;
    widget.setInputChannels({{QStringLiteral("epics3://source"), QStringLiteral("source")},
                             {QStringLiteral("internal://factor"), QString()}});
    widget.setOutputChannels({{QStringLiteral("internal://result"), QStringLiteral("result")},
                              {QStringLiteral("internal://other"), QString()}});
    const QString originalInputs = widget.getChannels();
    const QString originalOutputs = widget.getOutputChannelsJson();
    const auto expected = property == QStringLiteral("channels")
        ? widget.getInputChannels() : widget.getOutputChannels();

    CaScriptDialog dialog(&widget, property);
    QTableWidget *table = dialog.findChild<QTableWidget *>();
    QVERIFY(table);
    QCOMPARE(table->columnCount(), 2);
    QCOMPARE(table->rowCount(), expected.size());
    for (int row = 0; row < expected.size(); ++row) {
        QVERIFY(table->item(row, 0));
        QVERIFY(table->item(row, 1));
        QCOMPARE(table->item(row, 0)->text(), expected.at(row).channel);
        QCOMPARE(table->item(row, 1)->text(), expected.at(row).alias);
    }
    table->item(0, 0)->setText(QStringLiteral("internal://changed"));
    table->item(0, 1)->setText(QStringLiteral("changedAlias"));
    dialog.reject();
    QCOMPARE(widget.getChannels(), originalInputs);
    QCOMPARE(widget.getOutputChannelsJson(), originalOutputs);
}

void TestCaScript::channelDialogAddsAndRemovesRows_data()
{
    QTest::addColumn<QString>("property");
    QTest::newRow("inputs") << QStringLiteral("channels");
    QTest::newRow("outputs") << QStringLiteral("outputChannels");
}

void TestCaScript::channelDialogAddsAndRemovesRows()
{
    QFETCH(QString, property);
    caScript widget;
    QVERIFY(widget.setProperty(property.toLatin1().constData(), QStringLiteral(
        "[{\"channel\":\"internal://first\",\"alias\":\"first\"},"
        "{\"channel\":\"internal://second\",\"alias\":\"\"}]")));
    const QString originalInputs = widget.getChannels();
    const QString originalOutputs = widget.getOutputChannelsJson();
    CaScriptDialog dialog(&widget, property);
    QTableWidget *table = dialog.findChild<QTableWidget *>();
    QPushButton *add = dialog.findChild<QPushButton *>(QStringLiteral("addChannel"));
    QPushButton *remove = dialog.findChild<QPushButton *>(QStringLiteral("removeChannel"));
    QVERIFY(table);
    QVERIFY(add);
    QVERIFY(remove);

    add->click();
    QCOMPARE(table->rowCount(), 3);
    QVERIFY(table->item(2, 0));
    QVERIFY(table->item(2, 1));
    QVERIFY(table->item(2, 0)->text().isEmpty());
    QVERIFY(table->item(2, 1)->text().isEmpty());
    table->item(2, 0)->setText(QStringLiteral("internal://third"));
    table->item(2, 1)->setText(QStringLiteral("third"));
    table->selectRow(0);
    remove->click();
    QCOMPARE(table->rowCount(), 2);
    QCOMPARE(table->item(0, 0)->text(), QStringLiteral("internal://second"));
    QVERIFY(table->item(0, 1)->text().isEmpty());
    QCOMPARE(table->item(1, 0)->text(), QStringLiteral("internal://third"));
    QCOMPARE(table->item(1, 1)->text(), QStringLiteral("third"));
    dialog.reject();
    QCOMPARE(widget.getChannels(), originalInputs);
    QCOMPARE(widget.getOutputChannelsJson(), originalOutputs);
}

void TestCaScript::channelDialogSavesThroughDesignerCursor_data()
{
    QTest::addColumn<QString>("property");
    QTest::newRow("inputs") << QStringLiteral("channels");
    QTest::newRow("outputs") << QStringLiteral("outputChannels");
}

void TestCaScript::channelDialogSavesThroughDesignerCursor()
{
    QFETCH(QString, property);
    FakeFormWindow form;
    caScript widget(&form);
    widget.setInputChannels({{QStringLiteral("epics3://source"), QStringLiteral("source")},
                             {QStringLiteral("internal://factor"), QString()}});
    widget.setOutputChannels({{QStringLiteral("internal://result"), QStringLiteral("result")},
                              {QStringLiteral("internal://other"), QString()}});
    CaScriptDialog dialog(&widget, property);
    QTableWidget *table = dialog.findChild<QTableWidget *>();
    QDialogButtonBox *buttons = dialog.findChild<QDialogButtonBox *>();
    QVERIFY(table);
    QVERIFY(buttons);
    QPushButton *save = buttons->button(QDialogButtonBox::Ok);
    QVERIFY(save);
    table->item(0, 0)->setText(QStringLiteral("internal://changed"));
    table->item(0, 1)->setText(QStringLiteral("changed"));
    const QString secondChannel = table->item(1, 0)->text();
    QSignalSpy accepted(&dialog, &QDialog::accepted);
    save->click();
    QCOMPARE(accepted.count(), 1);
    const auto *cursor = form.fakeCursor();
    QVERIFY(cursor->properties.isEmpty());
    QCOMPARE(cursor->propertyWidget, static_cast<QWidget *>(&widget));
    const auto &saved = cursor->widgetProperties;
    QCOMPARE(saved.size(), 1);
    QVERIFY(saved.contains(property));
    const QJsonDocument expected = QJsonDocument::fromJson(QStringLiteral(
        "[{\"channel\":\"internal://changed\",\"alias\":\"changed\"},"
        "{\"channel\":\"%1\",\"alias\":\"\"}]").arg(secondChannel).toUtf8());
    QVERIFY(QJsonDocument::fromJson(saved.value(property).toString().toUtf8()) == expected);
}

void TestCaScript::channelDialogRejectsInvalidConfiguration_data()
{
    QTest::addColumn<QString>("property");
    QTest::newRow("inputs") << QStringLiteral("channels");
    QTest::newRow("outputs") << QStringLiteral("outputChannels");
}

void TestCaScript::channelDialogRejectsInvalidConfiguration()
{
    QFETCH(QString, property);
    FakeFormWindow form;
    caScript widget(&form);
    QVERIFY(widget.setProperty(property.toLatin1().constData(), QStringLiteral(
        "[{\"channel\":\"internal://first\",\"alias\":\"first\"},"
        "{\"channel\":\"internal://second\",\"alias\":\"second\"}]")));
    CaScriptDialog dialog(&widget, property);
    QTableWidget *table = dialog.findChild<QTableWidget *>();
    QDialogButtonBox *buttons = dialog.findChild<QDialogButtonBox *>();
    QVERIFY(table);
    QVERIFY(buttons);
    QPushButton *save = buttons->button(QDialogButtonBox::Ok);
    QVERIFY(save);
    QSignalSpy accepted(&dialog, &QDialog::accepted);
    const auto *cursor = form.fakeCursor();
    table->item(1, 1)->setText(QStringLiteral("first"));
    save->click();
    QCOMPARE(accepted.count(), 0);
    QVERIFY(cursor->properties.isEmpty());
    QVERIFY(cursor->widgetProperties.isEmpty());
    QLabel *error = dialog.findChild<QLabel *>(QStringLiteral("configurationError"));
    QVERIFY(error);
    QVERIFY(!error->text().isEmpty());
    table->item(1, 1)->setText(QStringLiteral("second"));
    table->item(0, 0)->setText(QStringLiteral("   "));
    save->click();
    QCOMPARE(accepted.count(), 0);
    QVERIFY(cursor->properties.isEmpty());
    QVERIFY(cursor->widgetProperties.isEmpty());
    QVERIFY(!error->text().isEmpty());
    table->item(0, 0)->setText(QStringLiteral("internal://first"));
    save->click();
    QCOMPARE(accepted.count(), 1);
    QVERIFY(cursor->properties.isEmpty());
    QCOMPARE(cursor->propertyWidget, static_cast<QWidget *>(&widget));
    QVERIFY(cursor->widgetProperties.contains(property));
}

void TestCaScript::inputConfigurationSurvivesJsonRoundTrip()
{
    const QList<caScript::InputChannel> inputs = {
        {QStringLiteral("epics3://PACMAN:PACMAN_USER_SCORE"), QStringLiteral("score")},
        {QStringLiteral("internal://scriptFactor"), QString()}
    };
    caScript widget;
    widget.setInputChannels(inputs);

    const int index = widget.metaObject()->indexOfProperty("channels");
    QVERIFY(index >= 0);
    QVERIFY(widget.metaObject()->property(index).isStored());

    const QString json = widget.property("channels").toString();
    const QJsonDocument expected = QJsonDocument::fromJson(R"([
        {"channel": "epics3://PACMAN:PACMAN_USER_SCORE", "alias": "score"},
        {"channel": "internal://scriptFactor", "alias": ""}
    ])");
    QVERIFY(QJsonDocument::fromJson(json.toUtf8()) == expected);

    caScript restored;
    QVERIFY(restored.setProperty("channels", json));
    const QList<caScript::InputChannel> restoredInputs = restored.getInputChannels();
    QCOMPARE(restoredInputs.size(), inputs.size());
    for (int i = 0; i < inputs.size(); ++i) {
        QCOMPARE(restoredInputs.at(i).channel, inputs.at(i).channel);
        QCOMPARE(restoredInputs.at(i).alias, inputs.at(i).alias);
    }
    QVERIFY(restored.inputConfigurationErrors().isEmpty());
}

void TestCaScript::executionModesRespectConnectionFreshness()
{
    caScript widget;
    widget.setDisplayMode(caScript::Status);
    QVERIFY(widget.setProperty("executionMode", caScript::DataDriven));
    const QMetaProperty property = widget.metaObject()->property(widget.metaObject()->indexOfProperty("executionMode"));
    QVERIFY(property.isEnumType());
    widget.setInputChannels({{"first", "a"}, {"second", ""}});
    widget.setScript("if (inputs.a.value !== 1 || inputs.second.value !== 2) throw 'bad snapshot';");
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.startTriggers();
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Waiting for sample: a (+1 more)"));
    widget.executeScript();
    QVERIFY(finished.isEmpty());
    const QVariantMap connected = {{"connected", true}};
    const QVariantMap disconnected = {{"connected", false}};
    widget.updateInputSample(0, connected, 1);
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Waiting for sample: second"));
    widget.updateInputMetadata(1, connected);
    widget.executeScript();
    QVERIFY(finished.isEmpty());
    widget.updateInputSample(1, connected, 2);
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Idle"));

    widget.executeScript();
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Running"));
    widget.updateInputMetadata(1, disconnected);
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Running"));
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.last().first().toBool());
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Disconnected: second"));
    widget.updateInputMetadata(1, connected);
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Waiting for sample: second"));
    widget.executeScript();
    QCOMPARE(finished.count(), 1);
    widget.updateInputSample(1, connected, 2);
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Succeeded"));
    QCOMPARE(finished.count(), 1); // Readiness feedback never runs the script.

    widget.updateInputSample(0, connected, QVariant());
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Waiting for sample: a"));
    widget.setExecutionMode(caScript::Constant);
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Succeeded"));
    widget.setExecutionMode(caScript::DataDriven);
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Waiting for sample: a"));
    widget.setInputChannels(widget.getInputChannels());
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Waiting for sample: a (+1 more)"));
}

void TestCaScript::constantModeAllowsMissingInputs()
{
    caScript widget;
    QVERIFY(widget.setProperty("executionMode", caScript::Constant));
    widget.setScript("if (Object.keys(inputs).length !== 0) throw 'unexpected input';");
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.last().first().toBool());
    widget.setInputChannels({{"source", "a"}});
    widget.setScript("if ('value' in inputs.a) throw 'unexpected value';");
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 2);
    QVERIFY(finished.last().first().toBool());
    widget.updateInputMetadata(0, {{"connected", true}});
    widget.updateInputValue(0, 42);
    widget.updateInputMetadata(0, {{"connected", false}});
    widget.setScript("if (inputs.a.connected !== false || inputs.a.value !== 42) throw 'lost snapshot';");
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 3);
    QVERIFY(finished.last().first().toBool());
}

void TestCaScript::nativeTimestampLookup()
{
    caScript widget;
    widget.setInputChannels({{"first", "z"}, {"second", "a"}});
    QList<int> requests;
    widget.setTimestampLookup([&](int input) -> QVariant {
        requests.append(input);
        return input == 0 ? QVariant::fromValue(qint64(1700000000123LL)) : QVariant();
    });
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.setScript("if (typeof inputs.z.getTimestamp !== 'function') throw Error('Missing function');");
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.last().first().toBool());
    QVERIFY(requests.isEmpty());

    widget.setScript("this.oldLookup = inputs.z.getTimestamp;"
                     "if (inputs.z.getTimestamp() !== 1700000000123 || inputs.a.getTimestamp() !== null)"
                     " throw Error('Incorrect timestamp result');");
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 2);
    QVERIFY(finished.last().first().toBool());
    QCOMPARE(requests, (QList<int>{0, 1}));

    widget.setScript("if (this.oldLookup() !== null) throw Error('Stale lookup');");
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 3);
    QVERIFY(finished.last().first().toBool());
    QCOMPARE(requests, (QList<int>{0, 1}));
}

void TestCaScript::viewerTimeZone()
{
    caScript widget;
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QSignalSpy info(&widget, &caScript::scriptInfo);
    widget.setScript("console.log(viewer.timeZone); viewer.timeZone = 'changed';");
    const QString expected = QString::fromUtf8(QTimeZone::systemTimeZoneId());
    for (int run = 1; run <= 2; ++run) {
        widget.executeScript();
        QTRY_COMPARE(finished.count(), run);
        QVERIFY(finished.last().first().toBool());
        QCOMPARE(info.count(), run);
        QCOMPARE(info.last().first().toString(), expected);
    }
}

void TestCaScript::nativeTimestampDeadlineAndShutdown()
{
    caScript widget;
    widget.setInputChannels({{"source", "pv"}});
    widget.setScript("inputs.pv.getTimestamp();");
    widget.setTimestampLookup([](int) {
        QThread::msleep(1100);
        return QVariant::fromValue(qint64(1));
    });
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(!finished.last().first().toBool());

    widget.setTimestampLookup([](int) { return QVariant::fromValue(qint64(2)); });
    widget.setScript("if (inputs.pv.getTimestamp() !== 2) throw Error('Late timestamp');");
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 2);
    QVERIFY(finished.last().first().toBool());

    auto *closing = new caScript;
    closing->setInputChannels({{"source", "pv"}});
    closing->setScript("inputs.pv.getTimestamp();");
    bool closed = false;
    closing->setTimestampLookup([&](int) {
        delete closing;
        closed = true;
        return QVariant();
    });
    closing->executeScript();
    QTRY_VERIFY(closed);
}

void TestCaScript::monitorTriggerPolicies_data()
{
    QTest::addColumn<int>("trigger");
    QTest::newRow("any-input") << 1;
    QTest::newRow("selected-input") << 2;
    QTest::newRow("minimum-interval") << 3;
}

void TestCaScript::monitorTriggerPolicies()
{
    QFETCH(int, trigger);
    caScript widget;
    QVERIFY(widget.setProperty("triggerMode", trigger));
    QVERIFY(widget.setProperty("triggerInput", "b"));
    QVERIFY(widget.setProperty("triggerInterval", 1000));
    widget.setExecutionMode(caScript::DataDriven);
    widget.setInputChannels({{"first", "a"}, {"second", "b"}});
    widget.setOutputChannels({{"target", "result"}});
    widget.setScript("outputs.result.value = inputs.a.value + inputs.b.value;");
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QSignalSpy outputs(&widget, &caScript::outputValuesReady);
    widget.updateInputMetadata(0, {{"connected", true}});
    widget.updateInputValue(0, 1);
    widget.updateInputMetadata(1, {{"connected", true}});
    widget.updateInputValue(1, 2);
    QVERIFY(finished.isEmpty());
    QVERIFY(QMetaObject::invokeMethod(&widget, "startTriggers", Qt::DirectConnection));
    widget.updateInputValue(0, 10);
    int expected = trigger == 2 ? 0 : 1;
    QTRY_COMPARE(finished.count(), expected);
    widget.updateInputValue(1, 20);
    if (trigger != 3) ++expected;
    QTRY_COMPARE(finished.count(), expected);
    if (trigger == 3) {
        QTest::qWait(1050);
        QCOMPARE(finished.count(), expected); // No delayed replay, but the cache has the latest b.
        widget.updateInputValue(0, 11);
        ++expected;
        QTRY_COMPARE(finished.count(), expected);
    }
    QCOMPARE(outputs.last().first().toMap().value("result").toDouble(), trigger == 3 ? 31.0 : 30.0);
    if (trigger == caScript::SelectedInput) {
        widget.setDisplayMode(caScript::Status);
        widget.updateInputMetadata(0, {{"connected", false}});
        QCOMPARE(widget.getDisplayText(), QStringLiteral("Disconnected: a"));
        widget.updateInputValue(1, 21);
        QCOMPARE(finished.count(), expected);
        widget.updateInputSample(0, {{"connected", true}}, 12);
        QCOMPARE(widget.getDisplayText(), QStringLiteral("Succeeded"));
        QTest::qWait(60);
        QCOMPARE(finished.count(), expected);
        widget.updateInputValue(1, 22);
        QTRY_COMPARE(finished.count(), expected + 1);
    }
}

void TestCaScript::periodicTriggerRespectsMode_data()
{
    QTest::addColumn<int>("mode");
    QTest::newRow("constant-without-data") << int(caScript::Constant);
    QTest::newRow("data-driven-waits") << int(caScript::DataDriven);
}

void TestCaScript::periodicTriggerRespectsMode()
{
    QFETCH(int, mode);
    caScript widget;
    QVERIFY(widget.setProperty("triggerMode", 4));
    QVERIFY(widget.setProperty("triggerInterval", 30));
    widget.setExecutionMode(static_cast<caScript::ExecutionMode>(mode));
    widget.setInputChannels({{"source", "a"}});
    widget.setScript("if ('value' in inputs.a && inputs.a.value !== 42) throw 'bad value';");
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QTest::qWait(60);
    QVERIFY(finished.isEmpty()); // Designer construction must not start timers.
    connect(&widget, &caScript::scriptFinished, &widget, [&widget]() {
        widget.setProperty("triggerMode", 0);
    });
    QVERIFY(QMetaObject::invokeMethod(&widget, "startTriggers", Qt::DirectConnection));
    if (mode == caScript::DataDriven) {
        QTest::qWait(90);
        QVERIFY(finished.isEmpty());
        widget.updateInputMetadata(0, {{"connected", true}});
        widget.updateInputValue(0, 42);
        QVERIFY(finished.isEmpty());
    }
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.first().first().toBool());
    QTest::qWait(60);
    QCOMPARE(finished.count(), 1);
}

void TestCaScript::busyMonitorTriggersAreWarnedAndNotQueued()
{
    caScript widget;
    QVERIFY(widget.setProperty("triggerMode", 1));
    widget.setInputChannels({{"source", "a"}});
    widget.setOutputChannels({{"target", "result"}});
    widget.setScript("outputs.result.value = inputs.a.value;");
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QSignalSpy outputs(&widget, &caScript::outputValuesReady);
    QSignalSpy warnings(&widget, SIGNAL(scriptWarning(QString)));
    QVERIFY(warnings.isValid());
    QVERIFY(QMetaObject::invokeMethod(&widget, "startTriggers", Qt::DirectConnection));
    widget.updateInputValue(0, 10);
    widget.updateInputValue(0, 20);
    widget.updateInputValue(0, 21);
    widget.executeScript();
    QVERIFY(warnings.isEmpty());
    QTRY_COMPARE(finished.count(), 1);
    QCOMPARE(warnings.count(), 1);
    QCOMPARE(warnings.first().first().toString(), QStringLiteral("Skipped 3 triggers while busy."));
    QCOMPARE(outputs.last().first().toMap().value("result").toDouble(), 10.0);
    QTest::qWait(150);
    QCOMPARE(finished.count(), 1);
    widget.updateInputValue(0, 30);
    QTRY_COMPARE(finished.count(), 2);
    QCOMPARE(warnings.count(), 1);
    QCOMPARE(outputs.last().first().toMap().value("result").toDouble(), 30.0);
}

void TestCaScript::timeoutsDiscardOutputsAndDisableAfterFiveConsecutiveRuns()
{
    caScript widget;
    widget.setDisplayMode(caScript::Status);
    widget.setOutputChannels({{"target", "result"}});
    const QString endless = QStringLiteral("outputs.result.value = 42; while (true) {}");
    widget.setScript(endless);
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QSignalSpy outputs(&widget, &caScript::outputValuesReady);
    QSignalSpy warnings(&widget, &caScript::scriptWarning);
    QSignalSpy errors(&widget, SIGNAL(scriptError(QString)));
    // Four timeouts must still allow a successful run, which resets the streak.
    for (int i = 1; i <= 4; ++i) {
        widget.executeScript();
        if (i == 1) widget.executeScript();
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), i, 2500);
        QVERIFY(!finished.last().first().toBool());
        QVERIFY(outputs.isEmpty());
        QCOMPARE(widget.getDisplayText(), QStringLiteral("Timed out"));
        widget.setDisplayMode(caScript::Diagnostics);
        QVERIFY(widget.getDisplayText().contains(QStringLiteral("interrupted")));
        widget.setDisplayMode(caScript::Status);
    }
    widget.setScript("outputs.result.value = 7;");
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 5);
    QVERIFY(finished.last().first().toBool());
    QCOMPARE(outputs.count(), 1);
    QCOMPARE(outputs.first().first().toMap().value("result").toDouble(), 7.0);
    widget.setScript(endless);
    for (int i = 6; i <= 10; ++i) {
        widget.executeScript();
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), i, 2500);
        QVERIFY(!finished.last().first().toBool());
        QCOMPARE(outputs.count(), 1);
    }
    QCOMPARE(warnings.count(), 10);
    QVERIFY(warnings.contains({QStringLiteral("Skipped 1 trigger while busy.")}));
    QVERIFY(errors.isValid());
    QCOMPARE(errors.count(), 10); // Nine timeouts and a distinct disabled message.
    QVERIFY(errors.last().first().toString().contains("5 consecutive timeouts"));
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Disabled"));
    widget.setScript("outputs.result.value = 99;");
    widget.executeScript();
    QTest::qWait(60);
    QCOMPARE(finished.count(), 10);
    QCOMPARE(outputs.count(), 1);
    // Reload means constructing a new widget; no runtime property re-enables the old one.
    caScript reloaded;
    reloaded.setScript("var ok = true;");
    QSignalSpy reloadedFinished(&reloaded, &caScript::scriptFinished);
    reloaded.executeScript();
    QTRY_COMPARE(reloadedFinished.count(), 1);
    QVERIFY(reloadedFinished.first().first().toBool());
}

void TestCaScript::slowSuccessfulScriptOnlyWarns()
{
    caScript widget;
    widget.setOutputChannels({{"target", "result"}});
    widget.setScript("var end = Date.now() + 200; while (Date.now() < end) {} outputs.result.value = 42;");
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QSignalSpy outputs(&widget, &caScript::outputValuesReady);
    QSignalSpy warnings(&widget, &caScript::scriptWarning);
    QSignalSpy errors(&widget, SIGNAL(scriptError(QString)));
    QVERIFY(errors.isValid());
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.first().first().toBool());
    QCOMPARE(warnings.count(), 1);
    QVERIFY(warnings.first().first().toString().contains("100 ms"));
    QVERIFY(errors.isEmpty());
    QCOMPARE(outputs.first().first().toMap().value("result").toDouble(), 42.0);
    QTest::qWait(1000);
    QCOMPARE(warnings.count(), 1);
    QVERIFY(errors.isEmpty());
}

void TestCaScript::deadlineSurvivesGuiStall()
{
    caScript widget;
    widget.setOutputChannels({{"internal://target", "result"}});
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QSignalSpy outputs(&widget, &caScript::outputValuesReady);

    // The first console message confirms that the worker entered the script.
    connect(&widget, &caScript::scriptInfo, &widget, [](const QString &) { QThread::msleep(1400); });
    widget.setScript("const start = Date.now(); console.log('running');"
                     "while (Date.now() - start < 1150) {} outputs.result.value = 1;");
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(!finished.last().first().toBool());
    QVERIFY(outputs.isEmpty());

    widget.setScript("console.log('running'); outputs.result.value = 2;");
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 2);
    QVERIFY(finished.last().first().toBool());
    QCOMPARE(outputs.count(), 1);
    QCOMPARE(outputs.last().first().toMap().value("result").toInt(), 2);
}

void TestCaScript::closingBusyWidgetLeavesOtherWidgetResponsive()
{
    std::unique_ptr<caScript> busy(new caScript);
    busy->setScript("while (true) {}");
    busy->executeScript();
    QTest::qWait(50);
    caScript other;
    other.setScript("var ok = true;");
    QSignalSpy finished(&other, &caScript::scriptFinished);
    other.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.first().first().toBool());
    QElapsedTimer elapsed;
    elapsed.start();
    busy.reset();
    QVERIFY2(elapsed.elapsed() < 1500, "Closing an interrupted widget blocked the GUI thread.");
    other.executeScript();
    QTRY_COMPARE(finished.count(), 2);
    QVERIFY(finished.last().first().toBool());
}

void TestCaScript::consoleMessagesPreserveLevelsAndSuccess()
{
    caScript widget;
    widget.setScript("console.log('Grüezi', 42); console.warn('careful'); console.error('diagnostic');");
    QSignalSpy info(&widget, SIGNAL(scriptInfo(QString)));
    QSignalSpy warnings(&widget, &caScript::scriptWarning);
    QSignalSpy errors(&widget, &caScript::scriptError);
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    QVERIFY(info.isValid());
    for (int run = 1; run <= 2; ++run) {
        widget.executeScript();
        QTRY_COMPARE(finished.count(), run);
        QVERIFY(finished.last().first().toBool());
        QCOMPARE(info.count(), run);
        QCOMPARE(warnings.count(), run);
        QCOMPARE(errors.count(), run);
        QCOMPARE(info.last().first().toString(), QStringLiteral("Grüezi 42"));
        QCOMPARE(warnings.last().first().toString(), QStringLiteral("careful"));
        QCOMPARE(errors.last().first().toString(), QStringLiteral("diagnostic"));
    }
}

void TestCaScript::consoleFloodIsBoundedAndStillTimesOut()
{
    caScript widget;
    QSignalSpy info(&widget, &caScript::scriptInfo);
    QSignalSpy warnings(&widget, &caScript::scriptWarning);
    QSignalSpy errors(&widget, &caScript::scriptError);
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.setScript("for (var i = 0; i < 1000; ++i) { console.log('xyz'); }");
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(finished.last().first().toBool());
    QCOMPARE(info.count(), 100);
    QCOMPARE(warnings.count(), 1);
    QVERIFY(warnings.first().first().toString().contains("Console message limit"));

    info.clear();
    warnings.clear();
    widget.setScript("while (true) { console.log('xyz'); }");
    int ticks = 0;
    QTimer heartbeat;
    connect(&heartbeat, &QTimer::timeout, &widget, [&]() { ++ticks; });
    heartbeat.start(20);
    QElapsedTimer elapsed;
    elapsed.start();
    widget.executeScript();
    QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 2, 3000);
    QVERIFY(!finished.last().first().toBool());
    QVERIFY(elapsed.elapsed() < 2500);
    QVERIFY(ticks >= 5);
    QCOMPARE(info.count(), 100);
    QCOMPARE(warnings.count(), 2); // Console limit and 100 ms runtime warning.
    QCOMPARE(errors.count(), 1);
    QVERIFY(errors.first().first().toString().contains("1000 ms"));
}

void TestCaScript::scriptDiagnostics_data()
{
    QTest::addColumn<QString>("script");
    QTest::addColumn<QString>("expected");
    QTest::addColumn<bool>("lineTwo");
    QTest::newRow("runtime") << QStringLiteral("var x = 1;\nthrow new Error('meaningful failure');")
                            << QStringLiteral("meaningful failure") << true;
    QTest::newRow("syntax") << QStringLiteral("const broken = ;") << QStringLiteral("SyntaxError") << false;
    QTest::newRow("primitive") << QStringLiteral("throw 'primitive failure';") << QStringLiteral("primitive failure") << false;
    QTest::newRow("conversion") << QStringLiteral("inputs.a.convert(EpicsType.Short);")
                               << QStringLiteral("RangeError") << false;
}

void TestCaScript::scriptDiagnostics()
{
    QFETCH(QString, script);
    QFETCH(QString, expected);
    QFETCH(bool, lineTwo);
    caScript widget;
    widget.setInputChannels({{"source", "a"}});
    widget.updateInputValue(0, 1e100);
    widget.setScript(script);
    QSignalSpy errors(&widget, &caScript::scriptError);
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    QVERIFY(!finished.first().first().toBool());
    QCOMPARE(errors.count(), 1);
    const QString message = errors.first().first().toString();
    QVERIFY2(message.contains(expected), qPrintable(message));
    if (lineTwo) QVERIFY2(message.contains("line 2"), qPrintable(message));
}

void TestCaScript::debugDisplayModesRetainOutputAndDiagnostics()
{
    caScript widget;
    QCOMPARE(widget.getDisplayMode(), caScript::Hidden);
    QVERIFY(widget.getDisplayText().isEmpty());
    const int index = widget.metaObject()->indexOfProperty("displayMode");
    QVERIFY(index >= 0);
    const QMetaProperty property = widget.metaObject()->property(index);
    QVERIFY(property.isEnumType());
    QVERIFY(property.isDesignable());
    QCOMPARE(property.enumerator().keyCount(), 4);
    widget.updateLastOutput(QStringLiteral("internal://result"), 42);

    QVERIFY(widget.setProperty("displayMode", caScript::Diagnostics));
    QVERIFY(widget.getDisplayText().isEmpty());
    widget.setScript(QStringLiteral("throw new Error('test failure');"));
    QSignalSpy finished(&widget, &caScript::scriptFinished);
    widget.executeScript();
    QTRY_COMPARE(finished.count(), 1);
    const QString diagnostic = widget.getDisplayText();
    QVERIFY(diagnostic.startsWith(QStringLiteral("Error: ")));
    QVERIFY(diagnostic.contains(QStringLiteral("test failure")));
    widget.setDisplayMode(caScript::Status);
    QCOMPARE(widget.getDisplayText(), QStringLiteral("Failed"));
    widget.setDisplayMode(caScript::LastOutput);
    QCOMPARE(widget.getDisplayText(), QStringLiteral("internal://result = 42"));
    widget.setDisplayMode(caScript::Diagnostics);
    QCOMPARE(widget.getDisplayText(), diagnostic);
}
