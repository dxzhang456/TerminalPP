#ifndef CLOUDBROWSERTAB_H
#define CLOUDBROWSERTAB_H

#include <QWidget>
#include <QVector>
#include <QQueue>
#include <QPointer>
#include <QStringList>
#include <memory>
#include <optional>
#include "cloudprovider.h"
#include "editor/thememanager.h"

class QDirIterator;

class QTreeWidget;
class QTreeWidgetItem;
class QLabel;
class QLineEdit;
class QToolBar;

// Browses one connected cloud drive in a tree and acts on its files:
//   * navigate folders (double-click / back / up / refresh)
//   * Download a file to a chosen local path
//   * Open internally: text -> editor tab, image -> image view
//   * Open With...: download to temp, launch an external program the user picks
//   * Stream video: hand a resolved URL to the system/default player
//   * non text/image files are downloaded to a temp folder before opening
class CloudBrowserTab : public QWidget
{
    Q_OBJECT
public:
    // Takes ownership of `provider`.
    explicit CloudBrowserTab(CloudProvider *provider, const QString &title,
                             QWidget *parent = nullptr);
    // Declared (and defined in the .cpp) so the std::unique_ptr<QDirIterator>
    // member is destroyed where QDirIterator is a complete type.
    ~CloudBrowserTab() override;

    void applyTheme(const EditorTheme &theme);
    QString title() const { return m_title; }
    // Exposes the provider so the host (MainWindow) can wire a "save back to
    // remote" action on text files opened from this tab. Not owned by caller.
    CloudProvider *provider() const { return m_provider; }

signals:
    void statusMessage(const QString &msg);
    // Ask the host (MainWindow) to open a downloaded local file internally.
    // `remotePath` + `driveLabel` let the host remember where the file came
    // from, so Save can offer to push changes back to this same connection.
    // MainWindow will use libmagic to determine whether to open in EditorTab,
    // ImageEditorTab, or HexEditorTab.
    void openDownloadedFile(const QString &localPath, const QString &remotePath,
                            const QString &driveLabel);
    // Kept for backward compatibility
    void openTextFile(const QString &localPath, const QString &remotePath,
                      const QString &driveLabel);

public slots:
    void refresh();
    void goUp();
    void goBack();
    void uploadFiles();     // pick one or more files and upload to the current dir
    void uploadFolder();    // pick a folder and upload it (recreating subdirs)
    void makeFolder();      // create a new remote folder in the current dir

    // Explorer-style clipboard for remote entries. The clipboard is shared by
    // every browser tab, so items copied/cut in one connection (cloud drive,
    // shared folder, SFTP, FTP) can be pasted into any other connection.
    void copySelection();
    void cutSelection();
    void pasteClipboard();          // paste into the current folder
    void selectAllEntries();

public:
    static bool clipboardHasItems();

private slots:
    void onItemActivated(QTreeWidgetItem *item, int column);
    void onContextMenu(const QPoint &pos);
    void onListed(const QString &path, const QVector<CloudEntry> &entries);
    void onError(const QString &message);
    void onStreamReady(const QString &path, const QString &url);
    void onStreamFailed(const QString &path, const QString &message);

private:
    enum Kind { Text, Image, Video, Audio, Other };
    static Kind classify(const QString &name);
    // Sniff a downloaded buffer: true when it looks like human-readable text.
    // Lets files with an unknown/exotic extension still open in the editor.
    static bool looksLikeText(const QByteArray &sample);

    void navigateTo(const QString &path);
    QVector<CloudEntry> selectedEntries() const;
    void deleteSelected();
    void deleteNext();
    void moveSelectedTo(const QString &destination);
    QQueue<CloudEntry> m_deleteQueue;

    // ---- copy / cut / paste engine ----------------------------------------
    // A paste runs as a sequential state machine (one remote operation at a
    // time, because provider signals carry no request id):
    //   List -> Download (to a temp staging dir) -> MakeDirs -> Upload
    //   -> [cut only] DeleteFiles -> DeleteDirs -> Done
    // A cut within the same path-based connection (SMB / FTP / SFTP) is done
    // with server-side renames instead (phase Rename).
    struct PasteFile { CloudEntry src; QString rel; bool ok = true; };
    struct PasteJob {
        enum Phase { Rename, List, Download, MakeDirs, Upload,
                     DeleteFiles, DeleteDirs, Done };
        QPointer<CloudProvider> src;
        QPointer<CloudBrowserTab> srcTab;
        QString srcTitle;
        QString destDir;
        QString stageRoot;
        bool cut = false;
        QVector<CloudEntry> roots;
        QStringList rootNames;                       // target names in destDir
        QQueue<QPair<CloudEntry, QString>> dirsToList; // remote dir + relative path
        QVector<PasteFile> files;
        QStringList relDirs;      // relative dirs to create (parents first)
        QStringList srcDirs;      // source dirs, BFS order (deleted in reverse)
        Phase phase = List;
        int index = 0;
        int failures = 0;
    };
    std::unique_ptr<PasteJob> m_paste;
    void putSelectionOnClipboard(bool cut);
    void pasteInto(const QString &destDir);
    void pumpPaste();
    void finishPaste();
    QString tempDownloadPath(const QString &name) const;

    // Context-menu actions.
    void actionDownload(const CloudEntry &e);
    void actionOpenInternal(const CloudEntry &e);     // text/image
    void actionOpenAsText(const CloudEntry &e);       // force internal editor
    void actionOpenWith(const CloudEntry &e);         // external picker
    void actionStream(const CloudEntry &e);           // video/audio -> player
    void actionOpenDefault(const CloudEntry &e);      // OS default app
    void actionDelete(const CloudEntry &e);           // delete, with confirmation
    void actionRename(const CloudEntry &e);           // rename (file or folder)

    // Download `e` to a local path, then run `after(localPath)`.
    void downloadThen(const CloudEntry &e, const QString &localPath,
                      std::function<void(const QString &)> after);

    // Register a download in the TransferManager and wire the provider's
    // progress/finish/error signals to it, then start the download.
    void trackedDownload(const CloudEntry &e, const QString &localPath);
    // Register and start an upload of one local file into a remote directory.
    void trackedUpload(const QString &localPath, const QString &remoteDir);
    // Recursively upload a local directory tree, creating remote sub-folders.
    void uploadDirectory(const QString &localDir, const QString &remoteParent);

    // --- Streaming, sequential folder upload (memory-light) -----------------
    // Instead of enumerating the whole tree and queuing every file at once,
    // the tree is walked lazily with a QDirIterator and ONE file is uploaded
    // at a time; the next file is pulled from the iterator only when the
    // previous upload finishes. This keeps memory flat regardless of how many
    // files / how deep the folder is.
    // Folder upload/download concurrency limit is now dynamic (1 - 1000)
    // configured via TransferManager::instance()->maxTasks().

    struct FolderUpload {
        QString localRoot;     // chosen local folder
        QString remoteRoot;    // its remote destination (already made)
        std::unique_ptr<QDirIterator> it;   // lazy walker
        int done = 0;
        int inFlight = 0;      // files currently uploading (<= maxTasks())
        bool exhausted = false;// iterator drained
        bool active = false;
    };
    std::unique_ptr<FolderUpload> m_folderUp;
    void startFolderUpload(const QString &localRoot, const QString &remoteRoot);
    void pumpFolderUpload();            // upload the next streamed file
    // Map a local absolute path under localRoot to its remote parent dir.
    QString remoteParentFor(const QString &localAbsPath) const;
    // Streaming sequential folder download (symmetric to the upload above).
    struct FolderDownload {
        QString remoteRoot;    // chosen remote folder
        QString localRoot;     // local destination
        QQueue<CloudEntry> dirs;    // remote dirs still to list
        QQueue<QPair<QString,QString>> files;  // (remotePath, localPath) queue
        int done = 0;
        int inFlight = 0;      // files currently downloading (<= maxTasks())
        bool active = false;
        bool listing = false;
    };
    std::unique_ptr<FolderDownload> m_folderDn;
    void startFolderDownload(const CloudEntry &dir, const QString &localRoot);
    void pumpFolderDownload();

    // Streaming sequential/concurrent folder delete (memory-light)
    // Lazily lists directories, queues files to delete, deletes up to maxTasks()
    // files concurrently, tracking each file deletion in the TransferManager.
    // Finally removes the emptied directories in reverse order.
    struct FolderDelete {
        QString remoteRoot;    // root folder being deleted
        QQueue<CloudEntry> dirsToList;  // remote dirs still to list
        QVector<QString> dirsToDelete;  // post-order list of dirs to rmdir
        QQueue<QString> filesToDelete; // files queued for deletion
        int done = 0;
        int inFlight = 0;      // file deletes currently in flight (<= maxTasks())
        bool active = false;
        bool listing = false;
    };
    std::unique_ptr<FolderDelete> m_folderDel;
    void startFolderDelete(const CloudEntry &dir);
    void pumpFolderDelete();
    void trackedDelete(const QString &remotePath, bool isDir, const QString &name = QString());

    CloudProvider *m_provider = nullptr;
    std::optional<CloudEntry> m_pendingStream;
    QString m_title;
    QString m_currentPath;
    QVector<QString> m_history;      // back stack
    QVector<CloudEntry> m_entries;   // current listing

    QTreeWidget *m_tree = nullptr;
    QLineEdit *m_pathEdit = nullptr;
    QLabel *m_statusLabel = nullptr;
};

// Forward declaration used by the transfer wiring.
class TransferManager;

#endif // CLOUDBROWSERTAB_H
