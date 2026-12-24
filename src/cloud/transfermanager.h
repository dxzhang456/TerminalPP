#ifndef TRANSFERMANAGER_H
#define TRANSFERMANAGER_H

#include <QObject>
#include <QString>
#include <QVector>
#include <QDateTime>
#include <QPointer>

class CloudProvider;
class QNetworkReply;

// One upload or download transfer tracked by the TransferManager. Everything
// the transfer panel needs to show (name, direction, size, progress, speed,
// state) lives here so the UI is a pure view over this model.
struct TransferItem
{
    enum Direction { Download, Upload, Delete };
    enum State { Queued, Running, Paused, Completed, Failed, Canceled };

    int       id = 0;
    Direction direction = Download;
    State     state = Queued;

    QString   driveLabel;    // which cloud drive, e.g. "BaiduPan-work"
    QString   name;          // file display name
    QString   remotePath;    // path/id on the cloud
    QString   localPath;     // local file path

    qint64    bytesDone = 0;
    qint64    bytesTotal = 0;
    double    speedBps = 0;      // bytes/second (smoothed)
    QString   error;             // failure message when state == Failed

    QDateTime started;
    QDateTime finished;

    // The provider that owns this transfer (not owned here). Kept so retry can
    // re-issue the operation and so cancel can abort the right reply.
    QPointer<CloudProvider> provider;
    // The in-flight network reply (if any) so cancel() can abort it.
    QPointer<QNetworkReply> reply;
    // Smoothing helpers for the speed readout.
    QDateTime lastTick;
    qint64    lastBytes = 0;

    double percent() const {
        return bytesTotal > 0 ? (100.0 * double(bytesDone) / double(bytesTotal)) : 0.0;
    }
    bool isActive() const { return state == Queued || state == Running || state == Paused; }
    QString stateText() const;
    QString directionText() const;
};

// Application-wide registry of cloud transfers. Providers report progress here;
// the TransferPanel renders the list and issues cancel/remove/retry commands.
//
// The manager is UI-agnostic: it only holds state and emits change signals. The
// actual byte movement is performed by the providers, which call the begin /
// progress / finish / fail hooks below.
class TransferManager : public QObject
{
    Q_OBJECT
public:
    static TransferManager *instance();

    const QVector<TransferItem> &items() const { return m_items; }
    TransferItem *find(int id);

    // --- hooks called by providers / the browser tab ---
    // Register a new transfer and return its id. The caller fills remote/local
    // paths and direction; state starts Queued.
    int begin(TransferItem::Direction dir, const QString &driveLabel,
              const QString &name, const QString &remotePath,
              const QString &localPath, CloudProvider *provider,
              qint64 totalHint = 0);
    void markRunning(int id);
    void updateProgress(int id, qint64 done, qint64 total);
    void markCompleted(int id);
    void markFailed(int id, const QString &error);
    void markCanceled(int id);

    // Associate a running network reply so cancel() can abort it.
    void attachReply(int id, QNetworkReply *reply);

    // --- commands issued by the UI ---
    void cancel(int id);          // abort an active transfer
    void remove(int id);          // drop a finished/canceled entry from the list
    void retry(int id);           // re-issue a failed/canceled transfer
    void retryAllFailedUploads();
    int uploadTracked(const QString &localPath, const QString &remoteDir,
                      const QString &driveLabel, CloudProvider *provider);
    void clearFinished();         // remove all completed/failed/canceled entries

    // Maximum concurrent folder transfer tasks (1 - 1000).
    int maxTasks() const { return m_maxTasks; }
    void setMaxTasks(int maxTasks);

signals:
    void itemAdded(int id);
    void itemChanged(int id);
    void itemRemoved(int id);
    void maxTasksChanged(int maxTasks);

private:
    explicit TransferManager(QObject *parent = nullptr);
    int indexOf(int id) const;
    void pruneFinishedHistory();

    QVector<TransferItem> m_items;
    int m_nextId = 1;
    int m_maxTasks = 10;
    static constexpr int kMaxFinishedHistory = 2000;
};

#endif // TRANSFERMANAGER_H
