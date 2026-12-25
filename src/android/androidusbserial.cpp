#include "android/androidusbserial.h"
#include "android/androidintent.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJniEnvironment>
#include <QJniObject>
#include <QMutex>
#include <QMutexLocker>
#include <QMetaObject>
#include <jni.h>

namespace {

const char *kBridgeClass = "org/terminalpp/NativeBridge";

QMutex g_mutex;
QHash<int, AndroidUsbSerialPort *> g_ports;
int g_nextHandleId = 1;
bool g_nativesRegistered = false;

AndroidUsbSerialPort *lookupPort(int id)
{
    QMutexLocker lock(&g_mutex);
    return g_ports.value(id, nullptr);
}

QJniObject bridgeActivity()
{
    // QtNative.activity() gives us the QtActivity instance, which is the
    // Context every USB/Android API call here needs.
    return QJniObject::callStaticObjectMethod(
        "org/qtproject/qt/android/QtNative", "activity",
        "()Landroid/app/Activity;");
}

void ensureNativesRegistered();

} // namespace

// ---------------------------------------------------------------------------
// JNI entry points (called from UsbSerialBridge.java)
// ---------------------------------------------------------------------------
extern "C" {

JNIEXPORT void JNICALL Java_org_terminalpp_NativeBridge_nativeOnData(
    JNIEnv *env, jclass, jint id, jbyteArray chunk)
{
    if (!chunk)
        return;
    const jsize len = env->GetArrayLength(chunk);
    QByteArray data(static_cast<int>(len), Qt::Uninitialized);
    env->GetByteArrayRegion(chunk, 0, len,
                            reinterpret_cast<jbyte *>(data.data()));

    AndroidUsbSerialPort *port = lookupPort(id);
    if (!port)
        return;
    QMetaObject::invokeMethod(port, [port, data]() { port->handleData(data); },
                              Qt::QueuedConnection);
}

JNIEXPORT void JNICALL Java_org_terminalpp_NativeBridge_nativeOnError(
    JNIEnv *env, jclass, jint id, jstring message)
{
    const QString text = message ? QJniObject(message).toString() : QString();
    AndroidUsbSerialPort *port = lookupPort(id);
    if (!port)
        return;
    QMetaObject::invokeMethod(port, [port, text]() { port->handleError(text); },
                              Qt::QueuedConnection);
}

JNIEXPORT void JNICALL Java_org_terminalpp_NativeBridge_nativeOnClosed(
    JNIEnv *, jclass, jint id)
{
    AndroidUsbSerialPort *port = lookupPort(id);
    if (!port)
        return;
    QMetaObject::invokeMethod(port, [port]() { port->handleClosed(); },
                              Qt::QueuedConnection);
}

JNIEXPORT void JNICALL Java_org_terminalpp_NativeBridge_nativeOnNewIntent(
    JNIEnv *, jclass)
{
    AndroidIntentRelay::instance()->notifyNewIntent();
}

} // extern "C"

namespace {

void ensureNativesRegistered()
{
    if (g_nativesRegistered)
        return;

    static const JNINativeMethod methods[] = {
        {const_cast<char *>("nativeOnData"),
         const_cast<char *>("(I[B)V"),
         reinterpret_cast<void *>(Java_org_terminalpp_NativeBridge_nativeOnData)},
        {const_cast<char *>("nativeOnError"),
         const_cast<char *>("(ILjava/lang/String;)V"),
         reinterpret_cast<void *>(Java_org_terminalpp_NativeBridge_nativeOnError)},
        {const_cast<char *>("nativeOnClosed"),
         const_cast<char *>("(I)V"),
         reinterpret_cast<void *>(Java_org_terminalpp_NativeBridge_nativeOnClosed)},
        {const_cast<char *>("nativeOnNewIntent"),
         const_cast<char *>("()V"),
         reinterpret_cast<void *>(Java_org_terminalpp_NativeBridge_nativeOnNewIntent)},
    };

    QJniEnvironment env;
    if (env.registerNativeMethods(kBridgeClass, methods,
                                   int(sizeof(methods) / sizeof(methods[0])))) {
        g_nativesRegistered = true;
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Register the Java -> C++ callbacks as soon as the native library is loaded,
// so MainActivity can already report intents during onCreate().
// ---------------------------------------------------------------------------
extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *, void *)
{
    ensureNativesRegistered();
    return JNI_VERSION_1_6;
}

// ---------------------------------------------------------------------------
// AndroidUsbSerialPort
// ---------------------------------------------------------------------------
AndroidUsbSerialPort::AndroidUsbSerialPort(QObject *parent)
    : QObject(parent)
{
    ensureNativesRegistered();
}

AndroidUsbSerialPort::~AndroidUsbSerialPort()
{
    close();
}

QStringList AndroidUsbSerialPort::availablePorts()
{
    ensureNativesRegistered();

    QStringList ports;
    const QJniObject activity = bridgeActivity();
    if (!activity.isValid())
        return ports;

    const QJniObject json = QJniObject::callStaticObjectMethod(
        kBridgeClass, "listPorts",
        "(Landroid/content/Context;)Ljava/lang/String;", activity.object());
    if (!json.isValid())
        return ports;

    const QJsonDocument doc = QJsonDocument::fromJson(json.toString().toUtf8());
    for (const QJsonValue &value : doc.array()) {
        const QJsonObject obj = value.toObject();
        const QString name = obj.value(QStringLiteral("port")).toString();
        if (!name.isEmpty())
            ports << name;
    }
    return ports;
}

void AndroidUsbSerialPort::requestPermission(const QString &portName)
{
    ensureNativesRegistered();
    const QJniObject activity = bridgeActivity();
    if (!activity.isValid())
        return;
    const QJniObject name = QJniObject::fromString(portName);
    QJniObject::callStaticMethod<void>(
        kBridgeClass, "requestPermission",
        "(Landroid/content/Context;Ljava/lang/String;)V", activity.object(),
        name.object());
}

bool AndroidUsbSerialPort::open(const QString &portName, qint32 baudRate,
                                int dataBits, int parity, int stopBits,
                                int flow)
{
    ensureNativesRegistered();
    close();

    const QJniObject activity = bridgeActivity();
    if (!activity.isValid()) {
        emit errorText(QStringLiteral("Android activity unavailable."));
        return false;
    }

    {
        QMutexLocker lock(&g_mutex);
        m_handleId = g_nextHandleId++;
        g_ports.insert(m_handleId, this);
    }

    const QJniObject name = QJniObject::fromString(portName);
    const jboolean ok = QJniObject::callStaticMethod<jboolean>(
        kBridgeClass, "open", "(ILandroid/content/Context;Ljava/lang/String;IIIII)Z",
        m_handleId, activity.object(), name.object(), jint(baudRate), jint(dataBits),
        jint(parity), jint(stopBits), jint(flow));

    m_open = (ok == JNI_TRUE);
    if (!m_open) {
        QMutexLocker lock(&g_mutex);
        g_ports.remove(m_handleId);
        m_handleId = -1;
    }
    return m_open;
}

void AndroidUsbSerialPort::close()
{
    if (m_handleId < 0)
        return;

    const int id = m_handleId;
    m_handleId = -1;
    m_open = false;

    {
        QMutexLocker lock(&g_mutex);
        g_ports.remove(id);
    }
    ensureNativesRegistered();
    QJniObject::callStaticMethod<void>(kBridgeClass, "close", "(I)V", jint(id));
}

qint64 AndroidUsbSerialPort::write(const QByteArray &data)
{
    if (m_handleId < 0 || data.isEmpty())
        return 0;

    QJniEnvironment env;
    jbyteArray array = env.jniEnv()->NewByteArray(data.size());
    if (!array)
        return 0;
    env.jniEnv()->SetByteArrayRegion(array, 0, data.size(),
                                 reinterpret_cast<const jbyte *>(data.constData()));
    const jboolean ok = QJniObject::callStaticMethod<jboolean>(
        kBridgeClass, "write", "(I[B)Z", jint(m_handleId), array);
    env.jniEnv()->DeleteLocalRef(array);
    return ok == JNI_TRUE ? data.size() : 0;
}

void AndroidUsbSerialPort::handleData(const QByteArray &data)
{
    if (m_open && !data.isEmpty())
        emit dataReceived(data);
}

void AndroidUsbSerialPort::handleError(const QString &text)
{
    if (!text.isEmpty())
        emit errorText(text);
}

void AndroidUsbSerialPort::handleClosed()
{
    if (!m_open && m_handleId < 0)
        return;
    m_open = false;
    const int id = m_handleId;
    m_handleId = -1;
    if (id >= 0) {
        QMutexLocker lock(&g_mutex);
        g_ports.remove(id);
    }
    emit closed();
}
