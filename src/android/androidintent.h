#ifndef ANDROIDINTENT_H
#define ANDROIDINTENT_H

#include <QObject>
#include <QStringList>

// ---------------------------------------------------------------------------
// Pulls "Open with Terminal++" payloads (ACTION_VIEW / ACTION_SEND) from the
// Java activity.
//
// MainActivity copies every incoming content:// URI into the app cache and
// queues the resulting real paths; this relay asks for that queue and emits
// them as a signal, so main() can reuse the same tab-opening code path the
// desktop build uses for command-line file arguments.
// ---------------------------------------------------------------------------
class AndroidIntentRelay : public QObject
{
    Q_OBJECT
public:
    static AndroidIntentRelay *instance();

    // Fetch every file queued by the activity so far and emit filesReceived().
    void drainPendingFiles();

    // Called from the JNI callback when the activity received a new intent.
    void notifyNewIntent();

signals:
    void filesReceived(const QStringList &paths);

private:
    explicit AndroidIntentRelay(QObject *parent = nullptr);
};

#endif // ANDROIDINTENT_H
