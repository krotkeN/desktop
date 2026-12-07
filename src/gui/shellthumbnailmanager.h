/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <QByteArray>
#include <QCache>
#include <QHash>
#include <QMimeDatabase>
#include <QObject>
#include <QPointer>
#include <QSize>
#include <QString>
#include <functional>

class QLocalSocket;
class QNetworkReply;
class QTimer;

namespace OCC
{
class AccountState;
class BoundedThumbnailJob;
class Folder;
class SyncJournalFileRecord;

/**
 * Manages thumbnail preview admission, bounded in-memory caching, in-flight
 * coalescing, generation-safe eviction, per-account rate-limit backoff, and
 * bounded sibling prefetching for Windows CfApi shell extensions.
 */
class ShellThumbnailManager : public QObject
{
    Q_OBJECT
public:
    using ClockFn = std::function<qint64()>;
    using CompletionCallback = std::function<void(const QByteArray &imageData)>;

    struct ThumbnailCacheKey {
        QString accountId;
        QString folderAlias;
        QByteArray numericFileId;
        QByteArray etag;
        QSize size;

        friend bool operator==(const ThumbnailCacheKey &lhs, const ThumbnailCacheKey &rhs) = default;
        friend size_t qHash(const ThumbnailCacheKey &key, size_t seed = 0) noexcept
        {
            return qHashMulti(seed, key.accountId, key.folderAlias, key.numericFileId, key.etag, key.size.width(), key.size.height());
        }
    };

    explicit ShellThumbnailManager(QObject *parent = nullptr);
    ~ShellThumbnailManager() override;

    static QString fetchThumbnailPath();
    static QByteArray resolveNumericFileId(const Folder *folder, const SyncJournalFileRecord &record);
    static qint64 parseRetryAfterMs(const QByteArray &rawHeader, qint64 wallNowMs, qint64 fallbackMs);

    void setMaxConcurrentRequests(int maxConcurrent);
    void setMaxConcurrentPrefetchRequests(int maxConcurrentPrefetch);
    void setMaxPendingDemandRequests(int maxPending);
    void setMaxResponseBytes(qint64 maxBytes);
    void setRequestDeadlineMs(qint64 deadlineMs);
    void setPrefetchLookahead(int lookahead);
    void setClockForTesting(ClockFn clockFn);
    void clearCache();
    void shutdown();

    void requestThumbnail(QLocalSocket *socket, const Folder *folder, const SyncJournalFileRecord &record, const QSize &size, CompletionCallback onComplete);

    void evictForAccount(const QString &accountId, bool clearThrottle = false);
    void evictForFolder(const QString &folderAlias);

private:
    struct CachedThumbnail {
        QByteArray imageData;
        qint64 storedAtMs = 0;
        bool isNegative = false;
    };

    struct DemandWaiter {
        QPointer<QLocalSocket> socket;
        CompletionCallback onComplete;
        qint64 deadlineMs = 0;
    };

    struct PendingRequest {
        ThumbnailCacheKey key;
        QString relativePath;
        QString directoryKey;
        QList<DemandWaiter> waiters;

        [[nodiscard]] bool isDemand() const
        {
            return !waiters.isEmpty();
        }
    };

    struct ActiveRequest {
        quint64 requestId = 0;
        quint64 accountGeneration = 0;
        quint64 folderGeneration = 0;
        QPointer<BoundedThumbnailJob> job;
        QPointer<QTimer> speculativeDeadlineTimer;
        QList<DemandWaiter> waiters;
        bool isDemand = false;
    };

    struct LastDirectoryState {
        QString accountId;
        QString folderAlias;
        QString directoryPath;
        QString lastFilePath;
        qint64 lastRequestMs = 0;
    };

    struct AccountThrottleState {
        qint64 requestCooldownUntilMs = 0;
        qint64 prefetchPausedUntilMs = 0;
        int consecutiveFailures = 0;
    };

    void connectLifecycleSignals();
    void watchAccountState(AccountState *accountState);
    [[nodiscard]] qint64 nowMs() const;
    void enqueueDemandRequest(QLocalSocket *socket,
                              const ThumbnailCacheKey &key,
                              const QString &relativePath,
                              const QString &directoryKey,
                              CompletionCallback onComplete);
    void attachWaiterLifecycleHandlers(QLocalSocket *socket, const ThumbnailCacheKey &key, qint64 deadlineMs);
    void removeWaiter(const QPointer<QLocalSocket> &socketPtr, const ThumbnailCacheKey &key, bool notifyEmpty);
    void maybeScheduleSiblingPrefetch(const Folder *folder, const QString &accountId, const SyncJournalFileRecord &record, const QSize &size);
    void dropQueuedPrefetches(const QString &accountIdFilter = {}, const QString &folderAliasFilter = {});
    void applyAccountThrottle(const QString &accountId, int httpStatus, const QByteArray &retryAfterHeader);
    [[nodiscard]] bool isThumbnailCached(const ThumbnailCacheKey &key, qint64 currentMs);
    [[nodiscard]] bool isThumbnailQueuedOrActive(const ThumbnailCacheKey &key) const;
    [[nodiscard]] bool isImageMimePath(const QString &relativePath) const;
    [[nodiscard]] bool revalidatePrefetchEntry(const PendingRequest &request, const Folder *folder) const;
    [[nodiscard]] int activePrefetchCount() const;
    void pruneDeadDemandWaiters();
    void drainQueue();

private:
    bool _isShuttingDown = false;
    ClockFn _clockFn;
    QMimeDatabase _mimeDb;
    QList<PendingRequest> _pendingQueue;
    QHash<ThumbnailCacheKey, ActiveRequest> _activeRequests;
    QCache<ThumbnailCacheKey, CachedThumbnail> _cache;
    QHash<QString, AccountThrottleState> _accountThrottle;
    QHash<QString, quint64> _accountGeneration;
    QHash<QString, quint64> _folderGeneration;
    LastDirectoryState _lastDirectory;
    quint64 _nextRequestId = 0;
    int _maxConcurrentRequests = 0;
    int _maxConcurrentPrefetchRequests = 0;
    int _maxPendingDemandRequests = 0;
    int _prefetchLookahead = 0;
    qint64 _maxResponseBytes = 0;
    qint64 _requestDeadlineMs = 0;
};
} // namespace OCC
