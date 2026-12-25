#include "android/androidintent.h"

#include <QMetaObject>

#ifdef Q_OS_ANDROID
#  include <QJniEnvironment>
#  include <QJniObject>
#endif

AndroidIntentRelay::AndroidIntentRelay(QObject *parent)
    : QObject(parent)
{
}

AndroidIntentRelay *AndroidIntentRelay::instance()
{
    static AndroidIntentRelay relay;
    return &relay;
}

void AndroidIntentRelay::notifyNewIntent()
{
#ifdef Q_OS_ANDROID
    QMetaObject::invokeMethod(this, [this]() { drainPendingFiles(); },
                              Qt::QueuedConnection);
#endif
}

void AndroidIntentRelay::drainPendingFiles()
{
#ifdef Q_OS_ANDROID
    QJniEnvironment env;
    jobjectArray array = static_cast<jobjectArray>(
        QJniObject::callStaticObjectMethod("org/terminalpp/MainActivity",
                                          "takePendingFiles",
                                          "()[Ljava/lang/String;")
            .object());
    if (!array)
        return;

    QStringList paths;
    const jsize count = env.jniEnv()->GetArrayLength(array);
    for (jsize i = 0; i < count; ++i) {
        auto element = static_cast<jstring>(env.jniEnv()->GetObjectArrayElement(array, i));
        if (!element)
            continue;
        paths << QJniObject(element).toString();
        env.jniEnv()->DeleteLocalRef(element);
    }
    env.jniEnv()->DeleteLocalRef(array);

    if (!paths.isEmpty())
        emit filesReceived(paths);
#endif
}
