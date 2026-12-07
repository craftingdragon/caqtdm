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

#include "cascript.h"

// The Apple compatibility macro conflicts with std::isnan in QtQml headers.
#ifdef isnan
#undef isnan
#endif

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJSEngine>
#include <QMetaEnum>
#include <QMutex>
#include <QMutexLocker>
#include <QSet>
#include <QThread>
#include <QPainter>
#include <QApplication>
#include <QTimer>
#include <QTimeZone>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <cmath>
#include <cstring>
#include <limits>

namespace {
using ScriptClock = std::chrono::steady_clock;
constexpr int maxWaveformSamples = 1024 * 1024;
constexpr int maxWaveformBytes = 4 * 1024 * 1024;
constexpr auto warningAfter = std::chrono::milliseconds(100);
constexpr auto timeoutAfter = std::chrono::milliseconds(1000);

QString readScriptResource(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

QVariant unpackNumericOutput(const QJSValue &buffer, QJSEngine *engine, ScriptClock::time_point deadline,
                             int &nonFiniteIndex)
{
    static_assert(sizeof(double) == 8, "Float64Array requires 64-bit doubles");
    const QVariant storage = buffer.toVariant();
    if (storage.userType() != QMetaType::QByteArray) return {};
    const QByteArray bytes = storage.toByteArray();
    if (bytes.isEmpty() || bytes.size() % sizeof(double) != 0
        || bytes.size() > maxWaveformSamples * int(sizeof(double))) return {};
    QVector<double> samples(bytes.size() / sizeof(double));
    std::memcpy(samples.data(), bytes.constData(), bytes.size());
    for (int i = 0; i < samples.size(); ++i) {
        if ((i % 256) == 0 && (engine->isInterrupted() || ScriptClock::now() >= deadline)) return {};
        if (!qIsFinite(samples.at(i))) {
            nonFiniteIndex = i;
            return {};
        }
    }
    return QVariant::fromValue(samples);
}

// One thread services deadlines for all widgets. A worker unregisters its engine
// under the same lock used to interrupt it, before it can finish or be destroyed.
class CaScriptWatchdog
{
public:
    CaScriptWatchdog() : m_thread([this]() { watch(); }) {}

    ~CaScriptWatchdog()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stopping = true;
        }
        m_changed.notify_one();
        m_thread.join();
    }

    static CaScriptWatchdog &instance()
    {
        static CaScriptWatchdog watchdog;
        return watchdog;
    }

    void arm(ScriptClock::time_point deadline, QJSEngine *engine)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_deadlines.emplace(deadline, engine);
        m_changed.notify_one();
    }

    void disarm(ScriptClock::time_point deadline, QJSEngine *engine)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto range = m_deadlines.equal_range(deadline);
        for (auto it = range.first; it != range.second; ++it) {
            if (it->second == engine) {
                m_deadlines.erase(it);
                m_changed.notify_one();
                break;
            }
        }
    }

private:
    void watch()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        while (!m_stopping) {
            if (m_deadlines.empty()) {
                m_changed.wait(lock);
                continue;
            }
            const auto deadline = m_deadlines.begin()->first;
            if (ScriptClock::now() < deadline) {
                m_changed.wait_until(lock, deadline);
                continue;
            }
            m_deadlines.begin()->second->setInterrupted(true);
            m_deadlines.erase(m_deadlines.begin());
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::multimap<ScriptClock::time_point, QJSEngine *> m_deadlines;
    bool m_stopping = false;
    std::thread m_thread;
};

QJSValue newDictionary(QJSEngine *engine)
{
    QJSValue dictionary = engine->newObject();
    dictionary.setPrototype(QJSValue(QJSValue::NullValue));
    return dictionary;
}

QJSValue inputValueToScript(QJSEngine *engine, const QVariant &value, ScriptClock::time_point deadline)
{
    if (value.userType() != QMetaType::QVariantList && value.userType() != QMetaType::QStringList)
        return engine->toScriptValue(value);
    const QVariantList elements = value.toList();
    QJSValue array = engine->newArray(elements.size());
    for (int i = 0; i < elements.size(); ++i) {
        if ((i % 256) == 0 && ScriptClock::now() >= deadline) break;
        array.setProperty(i, inputValueToScript(engine, elements.at(i), deadline));
    }
    return array;
}

struct NumericInputSample
{
    QByteArray bytes;
    caScript::EpicsType type;
    int count;
    int rows;
    int columns;
};
}

Q_DECLARE_METATYPE(NumericInputSample)

namespace {
bool validNumericInputSample(const NumericInputSample &sample)
{
    int elementSize;
    switch (sample.type) {
    case caScript::Double: elementSize = sizeof(double); break;
    case caScript::Float: elementSize = sizeof(float); break;
    case caScript::Short: elementSize = sizeof(qint16); break;
    case caScript::Long: elementSize = sizeof(qint32); break;
    case caScript::Char: elementSize = sizeof(quint8); break;
    default: return false;
    }
    const int rowCount = sample.rows > 0 ? sample.rows : 1;
    const int rowSize = sample.rows > 0 ? sample.columns : sample.count;
    return rowSize >= 0 && qint64(rowCount) * rowSize == sample.count
        && qint64(sample.count) * elementSize == sample.bytes.size();
}

template<class T>
QJSValue numericInputArray(QJSEngine *engine, const NumericInputSample &sample,
                           ScriptClock::time_point deadline)
{
    const int rowCount = sample.rows > 0 ? sample.rows : 1;
    const int rowSize = sample.rows > 0 ? sample.columns : sample.count;
    QJSValue result = engine->newArray(sample.rows > 0 ? rowCount : rowSize);
    const char *data = sample.bytes.constData();
    int index = 0;
    for (int row = 0; row < rowCount; ++row) {
        QJSValue values = sample.rows > 0 ? engine->newArray(rowSize) : result;
        for (int column = 0; column < rowSize; ++column, ++index) {
            if ((index % 256) == 0 && (engine->isInterrupted() || ScriptClock::now() >= deadline))
                return {};
            T value;
            std::memcpy(&value, data + qint64(index) * sizeof(T), sizeof(T));
            values.setProperty(column, QJSValue(double(value)));
        }
        if (sample.rows > 0) result.setProperty(row, values);
    }
    return result;
}

QJSValue numericInputValue(QJSEngine *engine, const NumericInputSample &sample,
                           ScriptClock::time_point deadline)
{
    switch (sample.type) {
    case caScript::Double: return numericInputArray<double>(engine, sample, deadline);
    case caScript::Float: return numericInputArray<float>(engine, sample, deadline);
    case caScript::Short: return numericInputArray<qint16>(engine, sample, deadline);
    case caScript::Long: return numericInputArray<qint32>(engine, sample, deadline);
    case caScript::Char: return numericInputArray<quint8>(engine, sample, deadline);
    default: return {};
    }
}

QVariantMap scalarConversion(const QVariant &value, caScript::EpicsType type)
{
    const auto failure = [](const QString &message) {
        return QVariantMap{{QStringLiteral("error"), message}};
    };
    if (type == caScript::String && value.userType() == QMetaType::QString) {
        return {{QStringLiteral("value"), value}};
    }
    bool ok = false;
    const double number = value.toDouble(&ok);
    if (!ok) return failure(QStringLiteral("Input cannot be converted to a number"));
    QVariant result;
    switch (type) {
    case caScript::String:
        result = QString::number(number, 'g', 17);
        break;
    case caScript::Double:
        result = number;
        break;
    case caScript::Float:
        if (qIsFinite(number) && qAbs(number) > std::numeric_limits<float>::max()) {
            return failure(QStringLiteral("Input exceeds the float range"));
        }
        result = double(float(number));
        break;
    default: {
        if (!qIsFinite(number)) return failure(QStringLiteral("Integer conversion requires a finite number"));
        double minimum;
        double maximum;
        switch (type) {
        case caScript::Short: minimum = -32768; maximum = 32767; break;
        case caScript::Long: minimum = -2147483648.0; maximum = 2147483647; break;
        case caScript::Char: minimum = 0; maximum = 255; break;
        case caScript::Enum: minimum = 0; maximum = 65535; break;
        default: return failure(QStringLiteral("Unknown EPICS conversion type"));
        }
        const double rounded = std::round(number);
        if (rounded < minimum || rounded > maximum) {
            return failure(QStringLiteral("Input exceeds the target range"));
        }
        result = double(std::llround(number));
        break;
    }
    }
    return {{QStringLiteral("value"), result}};
}
}

class CaScriptConsole : public QObject
{
    Q_OBJECT

public:
    explicit CaScriptConsole(QObject *parent) : QObject(parent) {}
    void reset() { m_messageCount = 0; }

public slots:
    void log(const QString &text) { send(QtInfoMsg, text); }
    void warn(const QString &text) { send(QtWarningMsg, text); }
    void error(const QString &text) { send(QtCriticalMsg, text); }

signals:
    void message(int level, const QString &text);

private:
    void send(int level, const QString &text)
    {
        // Bound queued GUI messages before they leave the worker thread.
        if (m_messageCount < 100) {
            ++m_messageCount;
            emit message(level, text);
        } else if (m_messageCount == 100) {
            ++m_messageCount;
            emit message(QtWarningMsg, tr("Console message limit (100 per execution) reached; further console messages suppressed."));
        }
    }

    int m_messageCount = 0;
};

class CaScriptNumericInput : public QObject
{
    Q_OBJECT

public:
    CaScriptNumericInput(QJSEngine *engine, const ScriptClock::time_point &deadline)
        : QObject(engine), m_engine(engine), m_deadline(deadline) {}

    Q_INVOKABLE QJSValue materialize(const QVariant &snapshot, const QString &key)
    {
        const QJSValue value = numericInputValue(m_engine, snapshot.value<NumericInputSample>(), m_deadline);
        if (!value.isArray()) m_engine->throwError(tr("Cannot prepare numeric input %1.").arg(key));
        return value;
    }

private:
    QJSEngine *m_engine;
    // A snapshot retained in JavaScript can first be read in a later run.
    const ScriptClock::time_point &m_deadline;
};

class CaScriptWorker : public QObject
{
    Q_OBJECT

    struct TimestampRequest {
        std::mutex mutex;
        std::condition_variable changed;
        QVariant value;
        bool done = false;
        bool cancelled = false;
    };

public:
    enum class WaveformError {
        Empty = 1, TooLong, MissingSample, AccessorSample, NonNumericSample, NonFiniteSample
    };
    Q_ENUM(WaveformError)

    explicit CaScriptWorker(caScript *owner) : m_owner(owner), m_console(new CaScriptConsole(this))
    {
        connect(m_console, &CaScriptConsole::message, this, &CaScriptWorker::message);
    }

    bool executionIsSlow()
    {
        QMutexLocker lock(&m_mutex);
        return m_active && ScriptClock::now() - m_started >= warningAfter;
    }

    void stop()
    {
        QMutexLocker lock(&m_mutex);
        m_stopping = true;
        if (m_timestampRequest) {
            std::lock_guard<std::mutex> lock(m_timestampRequest->mutex);
            m_timestampRequest->cancelled = true;
            m_timestampRequest->changed.notify_one();
        }
        if (m_engine) {
            m_engine->setInterrupted(true);
        }
    }

    Q_INVOKABLE QJSValue lookupTimestamp(int input, double run)
    {
        const QJSValue unavailable(QJSValue::NullValue);
        if (run != m_timestampRun || ScriptClock::now() >= m_deadline) return unavailable;

        const auto request = std::make_shared<TimestampRequest>();
        {
            QMutexLocker lock(&m_mutex);
            if (m_stopping || !m_active) return unavailable;
            m_timestampRequest = request;
        }
        const auto deadline = m_deadline;
        caScript *owner = m_owner;
        const bool queued = QMetaObject::invokeMethod(owner, [owner, input, request, deadline] {
            {
                std::lock_guard<std::mutex> lock(request->mutex);
                if (request->cancelled || ScriptClock::now() >= deadline) return;
            }
            const auto lookup = owner->m_timestampLookup;
            const QVariant value = lookup ? lookup(input) : QVariant();
            std::lock_guard<std::mutex> lock(request->mutex);
            if (request->cancelled || ScriptClock::now() >= deadline) return;
            request->value = value;
            request->done = true;
            request->changed.notify_one();
        }, Qt::QueuedConnection);

        QVariant result;
        {
            std::unique_lock<std::mutex> lock(request->mutex);
            if (queued) request->changed.wait_until(lock, deadline, [&] {
                return request->done || request->cancelled;
            });
            if (request->done && !request->cancelled) result = request->value;
            request->cancelled = true;
        }
        {
            QMutexLocker lock(&m_mutex);
            m_timestampRequest.reset();
        }
        return result.isValid() ? QJSValue(result.toDouble()) : unavailable;
    }

public slots:
    void execute(const QString &script, const QVariantMap &inputs, const QVariantMap &outputs)
    {
        const auto started = ScriptClock::now();
        const auto deadline = started + timeoutAfter;
        m_deadline = deadline;
        ++m_timestampRun;
        {
            QMutexLocker lock(&m_mutex);
            if (m_stopping) return;
            if (!m_engine) m_engine = new QJSEngine(this);
            m_engine->setInterrupted(false);
            m_started = started;
            m_active = true;
        }
        auto &watchdog = CaScriptWatchdog::instance();
        watchdog.arm(deadline, m_engine);
        const auto complete = [this, &watchdog, started, deadline](bool success, const QVariantMap &values,
                                                                  const QString &diagnostic,
                                                                  const QVariantMap &rejections = {}) {
            const auto completed = ScriptClock::now();
            watchdog.disarm(deadline, m_engine);
            {
                QMutexLocker lock(&m_mutex);
                m_active = false;
            }
            const bool timedOut = completed >= deadline;
            emit finished(success && !timedOut, timedOut ? QVariantMap() : values,
                          timedOut ? QVariantMap() : rejections, diagnostic,
                          timedOut, completed - started >= warningAfter);
        };
        if (!m_runScript.isCallable()) {
            const QString error = initializeBindings();
            if (!error.isEmpty()) {
                complete(false, {}, error);
                return;
            }
        }
        static const QString scriptWrapper = readScriptResource(QStringLiteral(":/caqtdm/scripts/cascript-wrapper.js"));
        if (scriptWrapper.isEmpty()) {
            complete(false, {}, tr("Cannot load the caScript wrapper."));
            return;
        }
        m_console->reset();
        QJSValue viewer = newDictionary(m_engine);
        viewer.setProperty(QStringLiteral("timeZone"), QString::fromUtf8(QTimeZone::systemTimeZoneId()));
        m_engine->globalObject().setProperty(QStringLiteral("viewer"), viewer);
        const QJSValue console = m_consoleFactory.call({m_engine->newQObject(m_console)});
        QJSValue types = newDictionary(m_engine);
        const QMetaEnum typeEnum = QMetaEnum::fromType<caScript::EpicsType>();
        for (int i = 0; i < typeEnum.keyCount(); ++i) {
            types.setProperty(QString::fromLatin1(typeEnum.key(i)), typeEnum.value(i));
        }
        QJSValue scriptInputs = newDictionary(m_engine);
        const QJSValue timestampWorker = m_engine->newQObject(this);
        for (auto it = inputs.constBegin(); it != inputs.constEnd(); ++it) {
            if (ScriptClock::now() >= deadline) {
                complete(false, {}, {});
                return;
            }
            QVariantMap channel = it.value().toMap();
            const int inputIndex = channel.take(QStringLiteral("timestampInputIndex")).toInt();
            QJSValue scriptChannel = newDictionary(m_engine);
            m_addTimestampLookup.call({scriptChannel, timestampWorker, QJSValue(inputIndex), QJSValue(m_timestampRun)});
            QJSValue numericSnapshot;
            for (auto property = channel.constBegin(); property != channel.constEnd(); ++property) {
                const QVariant &value = property.value();
                if (property.key() == QStringLiteral("rawBytes")) {
                    scriptChannel.setProperty(property.key(), QJSValue());
                } else if (value.userType() == qMetaTypeId<NumericInputSample>()) {
                    const auto sample = value.value<NumericInputSample>();
                    if (!validNumericInputSample(sample)) {
                        complete(false, {}, tr("Cannot prepare numeric input %1.").arg(it.key()));
                        return;
                    }
                    if (m_numericInputFactory.isCallable()) {
                        numericSnapshot = m_engine->toScriptValue(sample);
                        scriptChannel.setProperty(property.key(), QJSValue());
                    } else {
                        const QJSValue array = numericInputValue(m_engine, sample, deadline);
                        if (!array.isArray()) {
                            complete(false, {}, tr("Cannot prepare numeric input %1.").arg(it.key()));
                            return;
                        }
                        scriptChannel.setProperty(property.key(), array);
                    }
                } else {
                    scriptChannel.setProperty(property.key(), inputValueToScript(m_engine, value, deadline));
                }
            }
            scriptInputs.setProperty(it.key(), numericSnapshot.isUndefined() ? scriptChannel
                : m_numericInputFactory.call({scriptChannel, numericSnapshot, it.key()}));
            if (channel.contains(QStringLiteral("value"))) {
                // Convert the snapshot in C++; expose only the captured results to JavaScript.
                QVariantMap conversions;
                for (int i = 0; i < typeEnum.keyCount(); ++i) {
                    const auto type = static_cast<caScript::EpicsType>(typeEnum.value(i));
                    conversions.insert(QString::number(type), scalarConversion(channel.value(QStringLiteral("value")), type));
                }
                scriptChannel.setProperty(QStringLiteral("convert"),
                                          m_conversionFunction.call({m_engine->toScriptValue(conversions)}));
            }
            if (!channel.contains(QStringLiteral("rawBytes"))) continue;
            const QByteArray bytes = channel.value(QStringLiteral("rawBytes")).toByteArray();
            // The JavaScript ArrayBuffer can share storage with a QByteArray.
            const QByteArray copy(bytes.constData(), bytes.size());
            const QJSValue buffer = m_engine->toScriptValue(copy.isEmpty() ? QByteArray("", 0) : copy);
            scriptChannel.setProperty(QStringLiteral("rawBytes"), m_byteArrayConstructor.callAsConstructor({buffer}));
            // Decode the original snapshot in C++, independently of the displayed value.
            scriptChannel.setProperty(QStringLiteral("fromLatin1"),
                                      m_decodedTextFunction.call({QJSValue(QString::fromLatin1(bytes))}));
            scriptChannel.setProperty(QStringLiteral("fromUtf8"),
                                      m_decodedTextFunction.call({QJSValue(QString::fromUtf8(bytes))}));
        }
        if (m_engine->isInterrupted() || ScriptClock::now() >= deadline) {
            complete(false, {}, {});
            return;
        }
        QJSValue scriptOutputs = newDictionary(m_engine);
        QJSValue keys = m_engine->newArray(outputs.size());
        QJSValue configuredKeys = m_engine->newArray(outputs.size());
        int index = 0;
        for (auto it = outputs.constBegin(); it != outputs.constEnd(); ++it) {
            configuredKeys.setProperty(index, it.value().toString());
            keys.setProperty(index++, it.key());
            scriptOutputs.setProperty(it.key(), newDictionary(m_engine));
        }
        QString wrappedScript = scriptWrapper;
        wrappedScript.replace(QStringLiteral("    /* caScript body */"), script);
        const QJSValue function = m_engine->evaluate(wrappedScript, QStringLiteral("caScript"), 0);
        const QJSValue result = function.isCallable()
            ? m_runScript.call({function, scriptInputs, scriptOutputs, console, types, keys, configuredKeys}) : function;
        const bool success = !result.isError() && result.property(QStringLiteral("success")).toBool();
        QString diagnostic;
        if (!success) {
            diagnostic = result.isError() ? result.toString() : result.property(QStringLiteral("message")).toString();
            if (diagnostic.isEmpty()) diagnostic = tr("JavaScript execution failed.");
            const int line = result.property(QStringLiteral("lineNumber")).toInt();
            if (line > 0) diagnostic = tr("%1 (line %2)").arg(diagnostic).arg(line);
        }
        QVariantMap values;
        QVariantMap rejections;
        if (success) {
            const QJSValue scriptValues = result.property(QStringLiteral("values"));
            const QJSValue malformed = result.property(QStringLiteral("malformed"));
            const QJSValue unknown = result.property(QStringLiteral("unknown"));
            const int unknownCount = unknown.property(QStringLiteral("length")).toInt();
            for (int i = 0; i < unknownCount && ScriptClock::now() < deadline; ++i) {
                const QString key = unknown.property(static_cast<quint32>(i)).toString();
                rejections.insert(key, tr("Unknown output key \"%1\"").arg(key));
            }
            for (auto it = outputs.constBegin(); it != outputs.constEnd() && ScriptClock::now() < deadline; ++it) {
                if (malformed.hasOwnProperty(it.key())) {
                    const QString configuredKey = it.value().toString();
                    const QString key = configuredKey.isEmpty() ? it.key() : configuredKey;
                    const QJsonDocument subscript(QJsonArray{key});
                    const QString assignment = QStringLiteral("outputs%1.value")
                        .arg(QString::fromUtf8(subscript.toJson(QJsonDocument::Compact)));
                    rejections.insert(it.key(), tr("Output binding was replaced without a value. Assign to %1.")
                                      .arg(assignment));
                    continue;
                }
                if (!scriptValues.hasOwnProperty(it.key())) continue;
                const QJSValue output = scriptValues.property(it.key());
                const bool scalar = output.isBool() || output.isNumber() || output.isString();
                QVariant value;
                QString reason;
                if (scalar) {
                    value = output.toVariant();
                } else if (output.isArray()) {
                    const QJSValue snapshot = m_waveformSnapshot.call(
                        {output, QJSValue(maxWaveformSamples), m_waveformErrors});
                    if (snapshot.isObject() && !snapshot.isError() && !snapshot.hasOwnProperty(QStringLiteral("error"))) {
                        const int count = snapshot.property(QStringLiteral("length")).toInt();
                        QVector<double> samples;
                        samples.reserve(count);
                        for (int i = 0; i < count && ScriptClock::now() < deadline; ++i)
                            samples.append(snapshot.property(static_cast<quint32>(i)).toNumber());
                        if (samples.size() == count) value = QVariant::fromValue(samples);
                    } else if (snapshot.isObject() && !snapshot.isError()) {
                        reason = waveformErrorMessage(static_cast<WaveformError>(
                            snapshot.property(QStringLiteral("error")).toInt()),
                            snapshot.property(QStringLiteral("index")).toInt());
                    }
                } else if (output.isObject()) {
                    const QJSValue byteLength = m_bufferSize.call({output});
                    const double size = byteLength.isNumber() ? byteLength.toNumber() : -1;
                    if (size == 0) {
                        reason = tr("ArrayBuffer is empty");
                    } else if (size > maxWaveformBytes) {
                        reason = tr("ArrayBuffer exceeds the %1-byte limit").arg(maxWaveformBytes);
                    } else if (size > 0) {
                        const QVariant buffer = output.toVariant();
                        if (buffer.userType() == QMetaType::QByteArray) {
                            const QByteArray bytes = buffer.toByteArray();
                            // Qt 5 can share the JavaScript backing store with the QVariant.
                            if (bytes.size() == size)
                                value = QByteArray(bytes.constData(), bytes.size());
                        }
                    } else {
                        const QJSValue numeric = m_float64Snapshot.call(
                            {output, QJSValue(maxWaveformSamples), m_waveformErrors});
                        if (numeric.isObject() && !numeric.isError()) {
                            int nonFiniteIndex = -1;
                            value = unpackNumericOutput(numeric, m_engine, deadline, nonFiniteIndex);
                            if (nonFiniteIndex >= 0)
                                reason = waveformErrorMessage(WaveformError::NonFiniteSample, nonFiniteIndex);
                        } else if (numeric.isNumber()) {
                            reason = waveformErrorMessage(static_cast<WaveformError>(numeric.toInt()));
                        }
                    }
                }
                if (!value.isValid()) {
                    if (reason.isEmpty())
                        reason = tr("unsupported output value type, expected a scalar, numeric array, Float64Array, or ArrayBuffer");
                    rejections.insert(it.key(), reason);
                }
                values.insert(it.key(), value);
            }
        }
        complete(success, values, diagnostic, rejections);
    }

signals:
    void finished(bool success, const QVariantMap &values, const QVariantMap &rejections, const QString &diagnostic,
                  bool timedOut, bool slow);
    void message(int level, const QString &text);

private:
    static QString waveformErrorMessage(WaveformError error, int sample = -1)
    {
        switch (error) {
        case WaveformError::Empty:
            return tr("waveform is empty");
        case WaveformError::TooLong:
            return tr("waveform exceeds the %1-sample limit").arg(maxWaveformSamples);
        case WaveformError::MissingSample:
            return tr("waveform sample at index %1 is missing").arg(sample);
        case WaveformError::AccessorSample:
            return tr("waveform sample at index %1 uses a getter or setter").arg(sample);
        case WaveformError::NonNumericSample:
            return tr("waveform sample at index %1 is not a number").arg(sample);
        case WaveformError::NonFiniteSample:
            return tr("waveform sample at index %1 is not finite").arg(sample);
        }
        return {};
    }

    QString initializeBindings()
    {
        static const QString resourcePath = QStringLiteral(":/caqtdm/scripts/cascript-bindings.js");
        static const QString source = readScriptResource(resourcePath);
        if (source.isEmpty()) return tr("Cannot load caScript bindings.");

        const QJSValue bindings = m_engine->evaluate(source, resourcePath);
        if (bindings.isError()) return tr("Cannot initialize caScript bindings: %1").arg(bindings.toString());

        m_waveformErrors = newDictionary(m_engine);
        const QMetaEnum errors = QMetaEnum::fromType<WaveformError>();
        for (int i = 0; i < errors.keyCount(); ++i)
            m_waveformErrors.setProperty(QString::fromLatin1(errors.key(i)), errors.value(i));
        m_byteArrayConstructor = m_engine->globalObject().property(QStringLiteral("Uint8Array"));

        QJSValue numericInputFactory = bindings.property(QStringLiteral("createNumericInputFactory"));
        if (numericInputFactory.isCallable()) {
            m_numericInputFactory = numericInputFactory.call({
                m_engine->newQObject(new CaScriptNumericInput(m_engine, m_deadline))});
        }
        m_consoleFactory = bindings.property(QStringLiteral("consoleFactory"));
        m_decodedTextFunction = bindings.property(QStringLiteral("decodedTextFunction"));
        m_conversionFunction = bindings.property(QStringLiteral("conversionFunction"));
        m_bufferSize = bindings.property(QStringLiteral("bufferSize"));
        m_float64Snapshot = bindings.property(QStringLiteral("float64Snapshot"));
        m_waveformSnapshot = bindings.property(QStringLiteral("waveformSnapshot"));
        m_runScript = bindings.property(QStringLiteral("runScript"));
        m_addTimestampLookup = bindings.property(QStringLiteral("addTimestampLookup"));
        return m_runScript.isCallable() ? QString() : tr("Cannot initialize caScript bindings.");
    }

    caScript *m_owner;
    CaScriptConsole *m_console;
    QMutex m_mutex;
    QJSEngine *m_engine = nullptr;
    QJSValue m_runScript;
    QJSValue m_addTimestampLookup;
    double m_timestampRun = 0;
    std::shared_ptr<TimestampRequest> m_timestampRequest;
    QJSValue m_waveformErrors;
    QJSValue m_waveformSnapshot;
    QJSValue m_bufferSize;
    QJSValue m_float64Snapshot;
    QJSValue m_consoleFactory;
    QJSValue m_decodedTextFunction;
    QJSValue m_conversionFunction;
    QJSValue m_byteArrayConstructor;
    QJSValue m_numericInputFactory;
    ScriptClock::time_point m_deadline;
    bool m_stopping = false;
    ScriptClock::time_point m_started;
    bool m_active = false;
};

caScript::caScript(QWidget *parent) : QWidget(parent), m_triggerTimer(new QTimer(this)),
    m_warningTimer(new QTimer(this))
{
    connect(m_triggerTimer, &QTimer::timeout, this, &caScript::executeScript);
    connect(this, &caScript::inputValueUpdated, this, &caScript::handleInputTrigger);
    m_warningTimer->setSingleShot(true);
    m_warningTimer->setTimerType(Qt::PreciseTimer);
    connect(m_warningTimer, &QTimer::timeout, this, [this]() {
        if (m_worker->executionIsSlow()) {
            m_slowWarningEmitted = true;
            reportDiagnostic(QtWarningMsg, tr("Script execution exceeded 100 ms."));
        }
    });
}

caScript::~caScript()
{
    m_triggerTimer->stop();
    m_warningTimer->stop();
    if (m_executionThread) {
        m_worker->stop();
        m_executionThread->quit();
        m_executionThread->wait();
    }
}

void caScript::executeScript()
{
    if (m_executionDisabled) return;
    if (m_running) {
        ++m_skippedTriggers;
        return;
    }
    m_skippedTriggers = 0;
    const QStringList errors = inputConfigurationErrors() + outputConfigurationErrors()
                               + triggerConfigurationErrors();
    if (!errors.isEmpty()) {
        m_running = true;
        QTimer::singleShot(0, this, [this, errors]() {
            reportSkippedTriggers();
            reportConfigurationErrors(errors);
            m_running = false;
            emit scriptFinished(false);
        });
        return;
    }

    if (m_configurationFailed) {
        m_configurationFailed = false;
        setStatusText(tr("Idle"));
    }
    m_readinessActive = true;
    refreshInputWaitText();
    if (m_executionMode == DataDriven && m_readyInputs.size() != m_inputChannels.size()) return;

    m_running = true;
    setStatusText(tr("Running"));

    if (!m_executionThread) {
        m_executionThread = new QThread(this);
        m_worker = new CaScriptWorker(this);
        m_worker->moveToThread(m_executionThread);
        connect(m_executionThread, &QThread::finished, m_worker, &QObject::deleteLater);
        connect(m_worker, &CaScriptWorker::message, this, [this](int level, const QString &text) {
            reportDiagnostic(static_cast<QtMsgType>(level), text);
        });
        connect(m_worker, &CaScriptWorker::finished, this, [this](bool success, const QVariantMap &values,
                                                              const QVariantMap &rejections,
                                                              const QString &diagnostic,
                                                              bool timedOut, bool slow) {
            m_warningTimer->stop();
            reportSkippedTriggers();
            if (slow && !m_slowWarningEmitted)
                reportDiagnostic(QtWarningMsg, tr("Script execution exceeded 100 ms."));
            if (timedOut) {
                setStatusText(tr("Timed out"));
                reportDiagnostic(QtCriticalMsg, tr("Script execution interrupted after the 1000 ms time limit."));
                if (++m_consecutiveTimeouts >= 5) {
                    m_executionDisabled = true;
                    m_triggerTimer->stop();
                    setStatusText(tr("Disabled"));
                    reportDiagnostic(QtCriticalMsg, tr("Script disabled after 5 consecutive timeouts. Reload the panel to enable it again."));
                }
            } else {
                m_consecutiveTimeouts = 0;
                setStatusText(success ? tr("Succeeded") : tr("Failed"));
                if (!success) reportDiagnostic(QtCriticalMsg, diagnostic);
            }
            m_running = false;
            if (success && (!values.isEmpty() || !rejections.isEmpty())) emit outputValuesReady(values, rejections);
            emit scriptFinished(success);
        });
        m_executionThread->start();
    }
    QVariantMap snapshot;
    for (int i = 0; i < m_inputChannels.size(); ++i) {
        const InputChannel &input = m_inputChannels.at(i);
        QVariantMap channel = m_inputMetadata.value(i);
        channel.insert(QStringLiteral("timestampInputIndex"), i);
        if (m_inputValues.contains(i)) {
            channel.insert(QStringLiteral("value"), m_inputValues.value(i));
        }
        if (m_inputRawBytes.contains(i)) {
            channel.insert(QStringLiteral("rawBytes"), m_inputRawBytes.value(i));
        }
        snapshot.insert(input.alias.isEmpty() ? input.channel : input.alias, channel);
    }
    QVariantMap outputs;
    for (const OutputBinding &output : getOutputBindings()) {
        outputs.insert(output.key, output.configuredKey);
    }
    m_slowWarningEmitted = false;
    m_lastExecution.start();
    m_warningTimer->start(100);
    QMetaObject::invokeMethod(m_worker, "execute", Qt::QueuedConnection,
                              Q_ARG(QString, m_script), Q_ARG(QVariantMap, snapshot),
                              Q_ARG(QVariantMap, outputs));
}

void caScript::setTimestampLookup(std::function<QVariant(int)> lookup)
{
    m_timestampLookup = std::move(lookup);
}

void caScript::updateInputSample(int index, const QVariantMap &metadata, const QVariant &value,
                                 const QVariant &rawBytes)
{
    if (index < 0 || index >= m_inputChannels.size()) return;
    const auto key = QStringLiteral("connected");
    const bool connectionChanged = m_inputMetadata.value(index).value(key) != metadata.value(key);
    m_inputMetadata.insert(index, metadata);
    if (!metadata.value(key).toBool()) {
        updateInputReadiness(index, false, connectionChanged);
        return;
    }

    if (rawBytes.isValid()) m_inputRawBytes.insert(index, rawBytes.toByteArray());
    else m_inputRawBytes.remove(index);
    if (value.isValid()) m_inputValues.insert(index, value);
    else m_inputValues.remove(index);
    updateInputReadiness(index, value.isValid(), connectionChanged);
    if (value.isValid()) emit inputValueUpdated(index);
}

void caScript::updateNumericInputSample(int index, const QVariantMap &metadata, const QByteArray &bytes)
{
    const bool matrix = metadata.value(QStringLiteral("dimCount")).toInt() == 2;
    const QVariantList dimensions = metadata.value(QStringLiteral("dim")).toList();
    const NumericInputSample sample{
        bytes,
        static_cast<EpicsType>(metadata.value(QStringLiteral("fieldtype")).toInt()),
        metadata.value(QStringLiteral("valueCount")).toInt(),
        matrix ? dimensions.value(0).toInt() : 0,
        matrix ? dimensions.value(1).toInt() : 0
    };
    updateInputSample(index, metadata, QVariant::fromValue(sample), bytes);
}

void caScript::updateInputValue(int index, const QVariant &value)
{
    if (index >= 0 && index < m_inputChannels.size()) {
        m_inputValues.insert(index, value);
        updateInputReadiness(index,
                             value.isValid() && m_inputMetadata.value(index).value(QStringLiteral("connected")).toBool());
        emit inputValueUpdated(index);
    }
}

void caScript::updateInputRawBytes(int index, const QByteArray &bytes)
{
    if (index >= 0 && index < m_inputChannels.size()) {
        m_inputRawBytes.insert(index, bytes);
    }
}

void caScript::updateInputMetadata(int index, const QVariantMap &metadata)
{
    if (index >= 0 && index < m_inputChannels.size()) {
        const auto key = QStringLiteral("connected");
        const bool connectionChanged = m_inputMetadata.value(index).value(key) != metadata.value(key);
        m_inputMetadata.insert(index, metadata);
        updateInputReadiness(index, metadata.value(key).toBool() && m_readyInputs.contains(index), connectionChanged);
    }
}

void caScript::updateInputReadiness(int index, bool ready, bool connectionChanged)
{
    const bool wasReady = m_readyInputs.contains(index);
    if (ready) m_readyInputs.insert(index);
    else m_readyInputs.remove(index);
    if (wasReady != ready || connectionChanged) refreshInputWaitText();
}

void caScript::refreshInputWaitText()
{
    QString text;
    const int waiting = m_inputChannels.size() - m_readyInputs.size();
    if (m_readinessActive && m_executionMode == DataDriven && waiting > 0) {
        for (int i = 0; i < m_inputChannels.size(); ++i) {
            if (m_readyInputs.contains(i)) continue;
            const InputChannel &input = m_inputChannels.at(i);
            const QString name = input.alias.isEmpty() ? input.channel : input.alias;
            const QVariant connected = m_inputMetadata.value(i).value(QStringLiteral("connected"));
            text = connected.isValid() && !connected.toBool()
                ? tr("Disconnected: %1").arg(name)
                : tr("Waiting for sample: %1").arg(name);
            if (waiting > 1) text = tr("%1 (+%2 more)").arg(text, QString::number(waiting - 1));
            break;
        }
    }
    if (text != m_inputWaitText) {
        m_inputWaitText = text;
        if (m_displayMode == Status) update();
    }
}

void caScript::reportSkippedTriggers()
{
    const int skipped = m_skippedTriggers;
    m_skippedTriggers = 0;
    if (skipped == 1) reportDiagnostic(QtWarningMsg, tr("Skipped 1 trigger while busy."));
    else if (skipped > 1) reportDiagnostic(QtWarningMsg, tr("Skipped %1 triggers while busy.").arg(skipped));
}

caScript::DisplayMode caScript::getDisplayMode() const
{
    return m_displayMode;
}

void caScript::setDisplayMode(DisplayMode mode)
{
    m_displayMode = mode;
    update();
}

QString caScript::getDisplayText() const
{
    switch (m_displayMode) {
    case LastOutput: return m_lastOutputText;
    case Status:
        return !m_running && !m_executionDisabled && !m_configurationFailed && !m_inputWaitText.isEmpty()
            ? m_inputWaitText : m_statusText;
    case Diagnostics: return m_diagnosticText;
    case Hidden: return {};
    }
    return {};
}

QString caScript::getLastOutputText() const
{
    return m_lastOutputText;
}

void caScript::updateWriteOutcome(int written, int rejected, const QString &firstRejection)
{
    // A synchronous monitor notification may already have triggered the next run.
    if (m_running) return;
    if (rejected == 0) {
        setStatusText(tr("Succeeded (%1 written)").arg(written));
    } else if (written == 0) {
        setStatusText(tr("Writes rejected (%1)\n%2").arg(rejected).arg(firstRejection));
    } else {
        setStatusText(tr("Partial write (%1 written, %2 rejected)\n%3")
                      .arg(written).arg(rejected).arg(firstRejection));
    }
}

void caScript::setStatusText(const QString &text)
{
    m_statusText = text;
    if (m_displayMode == Status) update();
}

void caScript::reportDiagnostic(QtMsgType level, const QString &message)
{
    switch (level) {
    case QtWarningMsg:
        m_diagnosticText = tr("Warning: %1").arg(message);
        emit scriptWarning(message);
        break;
    case QtCriticalMsg:
        m_diagnosticText = tr("Error: %1").arg(message);
        emit scriptError(message);
        break;
    default:
        m_diagnosticText = tr("Info: %1").arg(message);
        emit scriptInfo(message);
        break;
    }
    if (m_displayMode == Diagnostics) update();
}

void caScript::reportConfigurationErrors(const QStringList &errors)
{
    m_configurationFailed = true;
    setStatusText(tr("Failed"));
    for (const QString &error : errors) reportDiagnostic(QtCriticalMsg, error);
}

void caScript::updateLastOutput(const QString &channel, const QVariant &value)
{
    m_lastOutputText = channel + QStringLiteral(" = ") + value.toString();
    if (m_displayMode == LastOutput) update();
}

void caScript::paintEvent(QPaintEvent *event)
{
    QWidget::paintEvent(event);
    const bool designer = qApp->property("APP_SOURCE").toString() == QStringLiteral("DESIGNER");
    if (!designer && m_displayMode == Hidden) return;
    QPainter painter(this);
    painter.fillRect(rect(), designer ? QColor(Qt::blue) : palette().color(QPalette::Window));
    painter.setPen(designer ? QColor(Qt::white) : palette().color(QPalette::WindowText));
    const QString text = designer ? objectName() : getDisplayText();
    painter.drawText(rect(), Qt::AlignCenter | Qt::TextWordWrap, text);
}

void caScript::startTriggers()
{
    m_triggersStarted = true;
    m_readinessActive = true;
    refreshInputWaitText();
    refreshTriggers();
}

void caScript::refreshTriggers()
{
    if (!m_triggersStarted) return;
    m_triggerTimer->stop();
    if (m_executionDisabled) return;
    const QStringList errors = triggerConfigurationErrors();
    if (!errors.isEmpty()) {
        reportConfigurationErrors(errors);
    } else {
        if (m_configurationFailed && inputConfigurationErrors().isEmpty() && outputConfigurationErrors().isEmpty()) {
            m_configurationFailed = false;
            setStatusText(tr("Idle"));
        }
        if (m_triggerMode == Periodic) m_triggerTimer->start(m_triggerInterval);
    }
}

void caScript::handleInputTrigger(int index)
{
    if (!m_triggersStarted || !triggerConfigurationErrors().isEmpty()) return;
    switch (m_triggerMode) {
    case AnyInput:
        break;
    case SelectedInput: {
        const InputChannel &input = m_inputChannels.at(index);
        if ((input.alias.isEmpty() ? input.channel : input.alias) != m_triggerInput) return;
        break;
    }
    case MinimumInterval:
        if (!m_running && m_lastExecution.isValid() && m_lastExecution.elapsed() < m_triggerInterval) return;
        break;
    default:
        return;
    }
    executeScript();
}

caScript::TriggerMode caScript::getTriggerMode() const
{
    return m_triggerMode;
}

void caScript::setTriggerMode(TriggerMode mode)
{
    m_triggerMode = mode;
    m_lastExecution.invalidate();
    refreshTriggers();
}

QString caScript::getTriggerInput() const
{
    return m_triggerInput;
}

void caScript::setTriggerInput(const QString &input)
{
    m_triggerInput = input;
    refreshTriggers();
}

int caScript::getTriggerInterval() const
{
    return m_triggerInterval;
}

void caScript::setTriggerInterval(int milliseconds)
{
    m_triggerInterval = milliseconds;
    refreshTriggers();
}

QStringList caScript::triggerConfigurationErrors() const
{
    if ((m_triggerMode == Periodic || m_triggerMode == MinimumInterval) && m_triggerInterval <= 0) {
        return {tr("Trigger interval must be greater than zero milliseconds.")};
    }
    if (m_triggerMode == SelectedInput) {
        for (const InputChannel &input : m_inputChannels) {
            if ((input.alias.isEmpty() ? input.channel : input.alias) == m_triggerInput) return {};
        }
        return {tr("Trigger input must match a configured input alias or unaliased channel name.")};
    }
    return {};
}

caScript::ExecutionMode caScript::getExecutionMode() const
{
    return m_executionMode;
}

void caScript::setExecutionMode(ExecutionMode mode)
{
    m_executionMode = mode;
    refreshInputWaitText();
}

QString caScript::getScript() const
{
    return m_script;
}

void caScript::setScript(const QString &script)
{
    m_script = script;
}

QString caScript::getChannels() const
{
    QJsonArray channels;
    for (const InputChannel &input : m_inputChannels) {
        QJsonObject entry;
        entry.insert(QStringLiteral("channel"), input.channel);
        entry.insert(QStringLiteral("alias"), input.alias);
        channels.append(entry);
    }
    return QString::fromUtf8(QJsonDocument(channels).toJson(QJsonDocument::Compact));
}

void caScript::setChannels(const QString &json)
{
    if (!channelBindingsEditable()) return;
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(json.toUtf8(), &error);
    if (error.error != QJsonParseError::NoError) {
        m_inputJsonError = tr("Invalid input channel JSON: %1").arg(error.errorString());
        return;
    }
    if (!document.isArray()) {
        m_inputJsonError = tr("Input channel JSON must be an array.");
        return;
    }

    QList<InputChannel> inputs;
    const QJsonArray entries = document.array();
    for (int i = 0; i < entries.size(); ++i) {
        const QJsonValue entry = entries.at(i);
        const QJsonObject object = entry.toObject();
        const QJsonValue channel = object.value(QStringLiteral("channel"));
        const QJsonValue alias = object.value(QStringLiteral("alias"));
        if (!entry.isObject() || !channel.isString()
            || (!alias.isUndefined() && !alias.isString())) {
            m_inputJsonError = tr("Input entry %1 requires a channel string and an optional alias string.").arg(i + 1);
            return;
        }
        inputs.append({channel.toString(), alias.toString()});
    }
    setInputChannels(inputs);
}

QList<caScript::InputChannel> caScript::getInputChannels() const
{
    return m_inputChannels;
}

void caScript::setInputChannels(const QList<InputChannel> &inputs)
{
    if (!channelBindingsEditable()) return;
    m_inputChannels = inputs;
    m_inputValues.clear();
    m_readyInputs.clear();
    m_inputRawBytes.clear();
    m_inputMetadata.clear();
    m_inputJsonError.clear();
    refreshInputWaitText();
    refreshTriggers();
}

QStringList caScript::inputConfigurationErrors() const
{
    QStringList errors = validateInputChannels(m_inputChannels);
    if (!m_inputJsonError.isEmpty()) {
        errors.prepend(m_inputJsonError);
    }
    return errors;
}

QString caScript::getOutputChannelsJson() const
{
    QJsonArray channels;
    for (const InputChannel &output : m_outputChannels) {
        QJsonObject entry;
        entry.insert(QStringLiteral("channel"), output.channel);
        entry.insert(QStringLiteral("alias"), output.alias);
        channels.append(entry);
    }
    return QString::fromUtf8(QJsonDocument(channels).toJson(QJsonDocument::Compact));
}

void caScript::setOutputChannelsJson(const QString &json)
{
    if (!channelBindingsEditable()) return;
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(json.toUtf8(), &error);
    if (error.error != QJsonParseError::NoError || !document.isArray()) {
        m_outputJsonError = tr("Output channels require a JSON array.");
        return;
    }
    QList<InputChannel> outputs;
    for (const QJsonValue &entry : document.array()) {
        const QJsonObject object = entry.toObject();
        if (!entry.isObject() || !object.value(QStringLiteral("channel")).isString()
            || (object.contains(QStringLiteral("alias")) && !object.value(QStringLiteral("alias")).isString())) {
            m_outputJsonError = tr("Output entries require a channel string and an optional alias string.");
            return;
        }
        outputs.append({object.value(QStringLiteral("channel")).toString(),
                        object.value(QStringLiteral("alias")).toString()});
    }
    setOutputChannels(outputs);
}

QList<caScript::InputChannel> caScript::getOutputChannels() const
{
    return m_outputChannels;
}

void caScript::setOutputChannels(const QList<InputChannel> &outputs)
{
    if (!channelBindingsEditable()) return;
    m_outputChannels = outputs;
    m_outputJsonError.clear();
}

QStringList caScript::outputConfigurationErrors() const
{
    QStringList errors = validateInputChannels(m_outputChannels);
    for (QString &error : errors) error.prepend(tr("Output: "));
    if (!m_outputJsonError.isEmpty()) errors.prepend(m_outputJsonError);
    if (!errors.isEmpty() || !m_channelBindingsFrozen) return errors;

    const auto bindings = getOutputBindings();
    QMap<QString, int> owners;
    for (int i = 0; i < bindings.size(); ++i) {
        const auto &binding = bindings.at(i);
        const QString &channel = m_outputChannels.at(i).channel;
        if (binding.target.isEmpty()) {
            errors.append(tr("Output channel \"%1\" resolved to an empty target.").arg(channel));
        }
        for (const QString &key : {binding.key, binding.configuredKey}) {
            if (key.isEmpty()) continue;
            const auto owner = owners.constFind(key);
            if (owner == owners.constEnd()) {
                owners.insert(key, i);
            } else {
                errors.append(tr("Output key \"%1\" conflicts between row %2 (\"%3\") and row %4 (\"%5\").")
                                  .arg(key).arg(owner.value() + 1).arg(m_outputChannels.at(owner.value()).channel)
                                  .arg(i + 1).arg(channel));
            }
        }
    }
    return errors;
}

void caScript::freezeChannelBindings(const QStringList &resolvedOutputTargets)
{
    if (!channelBindingsEditable()) return;
    Q_ASSERT(resolvedOutputTargets.size() == m_outputChannels.size());
    m_resolvedOutputTargets = resolvedOutputTargets;
    m_channelBindingsFrozen = true;
}

QList<caScript::OutputBinding> caScript::getOutputBindings() const
{
    QList<OutputBinding> bindings;
    bindings.reserve(m_outputChannels.size());
    for (int i = 0; i < m_outputChannels.size(); ++i) {
        const auto &output = m_outputChannels.at(i);
        const QString target = m_channelBindingsFrozen ? m_resolvedOutputTargets.at(i) : output.channel;
        const QString key = output.alias.isEmpty() ? target : output.alias;
        bindings.append({key, target, output.alias.isEmpty() && key != output.channel ? output.channel : QString()});
    }
    return bindings;
}

bool caScript::channelBindingsEditable()
{
    if (!m_channelBindingsFrozen) return true;
    reportDiagnostic(QtWarningMsg, tr("Channel bindings are fixed for this panel. Reload it to apply changes."));
    return false;
}

#include "cascript.moc"

QStringList caScript::validateInputChannels(const QList<InputChannel> &inputs)
{
    QStringList errors;
    QSet<QString> keys;

    for (const InputChannel &input : inputs) {
        if (input.channel.isEmpty()) {
            errors.append(tr("Input channel for alias \"%1\" is empty.").arg(input.alias));
            continue;
        }

        const QString key = input.alias.isEmpty() ? input.channel : input.alias;
        if (keys.contains(key)) {
            errors.append(tr("Duplicate input key \"%1\".").arg(key));
        } else {
            keys.insert(key);
        }
    }

    return errors;
}
