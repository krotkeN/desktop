/*
 * SPDX-FileCopyrightText: 2022 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include "shellthumbnailmanager.h"

#include <QByteArray>
#include <QHash>
#include <QLocalServer>
#include <QObject>
#include <QPair>
#include <QPointer>
#include <QSize>
#include <QVariant>

class QJsonDocument;
class QLocalSocket;
class QNetworkReply;
class QTimer;

namespace OCC
{
class Folder;
class LsColJob;
class SyncJournalFileRecord;

class ShellExtensionsServer : public QObject
{
    struct ThumbnailRequestInfo {
        QString path;
        QSize size;
        QString folderAlias;

        [[nodiscard]] bool isValid() const
        {
            return !path.isEmpty() && !size.isEmpty() && !folderAlias.isEmpty();
        }
    };

    struct CustomStateRequestInfo {
        QString path;
        QString folderAlias;

        bool isValid() const
        {
            return !path.isEmpty() && !folderAlias.isEmpty();
        }
    };

    struct CustomStateWaiter {
        QPointer<QLocalSocket> socket;
        QString relativeFilePath;
    };

    struct RunningLsColJob {
        quint64 jobId = 0;
        QPointer<LsColJob> job;
        QList<CustomStateWaiter> waiters;
    };

    Q_OBJECT
public:
    ShellExtensionsServer(QObject *parent = nullptr);
    ~ShellExtensionsServer() override;

    static QString getFetchThumbnailPath();

    void setIsSharedInvalidationInterval(qint64 interval);
    void setMaxConcurrentThumbnailRequests(int maxConcurrent);
    void setMaxPendingThumbnailRequests(int maxPending);
    void setMaxThumbnailResponseBytes(qint64 maxBytes);
    void setThumbnailRequestDeadlineMs(qint64 deadlineMs);
    [[nodiscard]] ShellThumbnailManager *thumbnailManager();

private:
    void handleNewConnection(QLocalSocket *socket);
    void handleIncomingMessage(QLocalSocket *socket, const QVariantMap &message);
    void sendJsonMessageWithVersion(QLocalSocket *socket, const QVariantMap &message);
    void sendEmptyDataAndCloseSession(QLocalSocket *socket);
    void sendThumbnailDataAndCloseSession(QLocalSocket *socket, const QByteArray &imageData);
    void closeSession(QLocalSocket *socket);
    void processCustomStateRequest(QLocalSocket *socket, const CustomStateRequestInfo &customStateRequestInfo);
    void completeCustomStateJob(const QPair<QString, QString> &jobKey, quint64 jobId);
    void processThumbnailRequest(QLocalSocket *socket, const ThumbnailRequestInfo &thumbnailRequestInfo);

    void parseCustomStateRequest(QLocalSocket *socket, const QVariantMap &message);
    void parseThumbnailRequest(QLocalSocket *socket, const QVariantMap &message);

    [[nodiscard]] static QString findFolderAliasForPath(const QString &itemPath);
    [[nodiscard]] static QString relativePathForFolder(const Folder *folder, const QString &itemPath);

private Q_SLOTS:
    void slotNewConnection();

private:
    bool _isShuttingDown = false;
    QHash<QPair<QString, QString>, RunningLsColJob> _runningLsColJobs;
    quint64 _nextLsColJobId = 0;
    qint64 _isSharedInvalidationInterval = 0;
    ShellThumbnailManager _thumbnailManager;
    // Declared last so any accepted QLocalSocket children cannot outlive server state if destroyed.
    QLocalServer _localServer;
};
} // namespace OCC
