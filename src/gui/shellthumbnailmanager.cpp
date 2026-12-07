/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "shellthumbnailmanager.h"
#include "account.h"
#include "accountmanager.h"
#include "accountstate.h"
#include "boundedthumbnailjob.h"
#include "folder.h"
#include "folderman.h"
#include <QDateTime>
#include <QLocalSocket>
#include <QLocale>
#include <QLoggingCategory>
#include <QNetworkReply>
#include <QTimeZone>
#include <QTimer>
#include <QUrlQuery>
#include <algorithm>
#include <chrono>
#include <limits>

using namespace Qt::StringLiterals;

namespace
{
Q_LOGGING_CATEGORY(lcShellThumbMgr, "nextcloud.gui.shellextensions.thumbnails", QtInfoMsg)

constexpr auto defaultMaxConcurrentRequests = 4;
constexpr auto defaultMaxPendingDemandRequests = 64;
constexpr auto maxCoalescedWaitersPerKey = 32;
constexpr auto maxThumbnailDimension = 2048;
constexpr auto defaultMaxResponseBytes = qint64{4} * 1024 * 1024;
constexpr auto defaultRequestDeadlineMs = qint64{10000};
constexpr auto thumbnailNetworkInactivityTimeoutMs = qint64{10000};
constexpr auto thumbnailCacheMaxBytes = qsizetype{16} * 1024 * 1024;
constexpr auto thumbnailCacheTtlMs = qint64{5} * 60 * 1000;
constexpr auto thumbnailNegativeCacheTtlMs = qint64{60} * 1000;
constexpr auto thumbnailNegativeCacheEntryCost = qsizetype{256};
constexpr auto defaultBackoffMs = qint64{60} * 1000;
constexpr auto minBackoffMs = qint64{15} * 1000;
constexpr auto maxRetryAfterMs = qint64{60} * 60 * 1000; // 1 hour ceiling to prevent overflow
constexpr auto davMinPaddedFileIdDigits = 8;

qint64 steadyClockNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

namespace OCC
{

ShellThumbnailManager::ShellThumbnailManager(QObject *parent)
    : QObject(parent)
    , _clockFn(steadyClockNowMs)
    , _cache(thumbnailCacheMaxBytes)
    , _maxConcurrentRequests(defaultMaxConcurrentRequests)
    , _maxPendingDemandRequests(defaultMaxPendingDemandRequests)
    , _maxResponseBytes(defaultMaxResponseBytes)
    , _requestDeadlineMs(defaultRequestDeadlineMs)
{
    connectLifecycleSignals();
}

ShellThumbnailManager::~ShellThumbnailManager()
{
    shutdown();
}

QString ShellThumbnailManager::fetchThumbnailPath()
{
    return QStringLiteral("/index.php/core/preview");
}

QByteArray ShellThumbnailManager::resolveNumericFileId(const Folder *folder, const SyncJournalFileRecord &record)
{
    if (folder) {
        const auto instanceId = folder->rootFileIdInstanceId();
        if (!instanceId.isEmpty() && record._fileId.size() > instanceId.size() && record._fileId.endsWith(instanceId)) {
            const auto candidate = record._fileId.chopped(instanceId.size());
            const auto allDigits = std::all_of(candidate.cbegin(), candidate.cend(), [](char ch) {
                return ch >= '0' && ch <= '9';
            });
            if (!candidate.isEmpty() && allDigits) {
                return candidate;
            }
        }
    }

    const auto prefix = record.numericFileId();
    // DAV pads numeric file IDs to at least 8 digits, so any >8-digit prefix is ambiguous without a
    // persisted rootFileIdInstanceId (e.g., 12345678 + 1abcde vs 123456781 + abcde, or 00021543 + 12345abcde).
    // Defer until discovery persists rootFileIdInstanceId rather than requesting a wrong preview ID.
    if (prefix.size() > davMinPaddedFileIdDigits) {
        return {};
    }

    return prefix;
}

qint64 ShellThumbnailManager::parseRetryAfterMs(const QByteArray &rawHeader, qint64 wallNowMs, qint64 fallbackMs)
{
    const auto trimmed = rawHeader.trimmed();
    if (trimmed.isEmpty()) {
        return fallbackMs;
    }

    auto ok = false;
    const auto seconds = trimmed.toLongLong(&ok);
    if (ok) {
        if (seconds <= 0) {
            return minBackoffMs;
        }
        const auto maxSeconds = maxRetryAfterMs / 1000;
        const auto clampedSeconds = qMin(seconds, maxSeconds);
        return qMax(minBackoffMs, clampedSeconds * 1000);
    }

    // RFC 9110 HTTP-date (IMF-fixdate / RFC 2822 compatible).
    const auto headerStr = QString::fromLatin1(trimmed);
    auto target = QDateTime::fromString(headerStr, Qt::RFC2822Date);
    if (!target.isValid()) {
        target = QLocale::c().toDateTime(headerStr, "ddd, dd MMM yyyy hh:mm:ss 'GMT'"_L1);
        if (target.isValid()) {
            target.setTimeZone(QTimeZone::utc());
        }
    }
    if (target.isValid()) {
        const auto deltaMs = target.toMSecsSinceEpoch() - wallNowMs;
        if (deltaMs > 0) {
            return qBound(minBackoffMs, deltaMs, maxRetryAfterMs);
        }
        return minBackoffMs;
    }

    return fallbackMs;
}

void ShellThumbnailManager::connectLifecycleSignals()
{
    if (auto *const accountManager = AccountManager::instance()) {
        for (const auto &accountState : accountManager->accounts()) {
            watchAccountState(accountState.data());
        }
        connect(accountManager, &AccountManager::accountAdded, this, [this](AccountState *accountState) {
            watchAccountState(accountState);
        });
        connect(accountManager, &AccountManager::accountRemoved, this, [this](AccountState *accountState) {
            if (accountState && accountState->account()) {
                evictForAccount(accountState->account()->id(), /*clearThrottle=*/true);
            }
        });
    }

    if (auto *const folderMan = FolderMan::instance()) {
        connect(folderMan, &FolderMan::folderListChanged, this, [this](const Folder::Map &folders) {
            if (_isShuttingDown) {
                return;
            }
            auto removedFolders = QSet<QString>{};
            for (const auto &key : _cache.keys()) {
                if (!folders.contains(key.folderAlias)) {
                    removedFolders.insert(key.folderAlias);
                }
            }
            for (const auto &entry : _pendingQueue) {
                if (!folders.contains(entry.key.folderAlias)) {
                    removedFolders.insert(entry.key.folderAlias);
                }
            }
            for (auto it = _activeRequests.cbegin(); it != _activeRequests.cend(); ++it) {
                if (!folders.contains(it.key().folderAlias)) {
                    removedFolders.insert(it.key().folderAlias);
                }
            }
            for (const auto &alias : removedFolders) {
                evictForFolder(alias);
            }
        });
    }
}

void ShellThumbnailManager::watchAccountState(AccountState *accountState)
{
    if (!accountState || !accountState->account()) {
        return;
    }
    const auto accountId = accountState->account()->id();
    connect(accountState, &AccountState::stateChanged, this, [this, accountId](AccountState::State state) {
        if (state != AccountState::Connected) {
            // Preserve server-advertised Retry-After cooldown across transient disconnects.
            evictForAccount(accountId, /*clearThrottle=*/false);
        }
    });
}

qint64 ShellThumbnailManager::nowMs() const
{
    return _clockFn ? _clockFn() : steadyClockNowMs();
}

void ShellThumbnailManager::setMaxConcurrentRequests(int maxConcurrent)
{
    _maxConcurrentRequests = qMax(1, maxConcurrent);
}

void ShellThumbnailManager::setMaxPendingDemandRequests(int maxPending)
{
    _maxPendingDemandRequests = qMax(1, maxPending);
}

void ShellThumbnailManager::setMaxResponseBytes(qint64 maxBytes)
{
    _maxResponseBytes = qMax<qint64>(1, maxBytes);
}

void ShellThumbnailManager::setRequestDeadlineMs(qint64 deadlineMs)
{
    _requestDeadlineMs = qMax<qint64>(50, deadlineMs);
}

void ShellThumbnailManager::setClockForTesting(ClockFn clockFn)
{
    _clockFn = clockFn ? std::move(clockFn) : ClockFn{steadyClockNowMs};
}

void ShellThumbnailManager::clearCache()
{
    _cache.clear();
    _accountThrottle.clear();
}

void ShellThumbnailManager::shutdown()
{
    if (_isShuttingDown) {
        return;
    }
    _isShuttingDown = true;

    _pendingQueue.clear();
    const auto activeRequests = std::move(_activeRequests);
    _activeRequests.clear();
    for (const auto &active : activeRequests) {
        if (active.job) {
            active.job->disconnect(this);
            if (auto *const reply = active.job->reply(); reply && reply->isRunning()) {
                reply->abort();
            }
        }
    }
    _cache.clear();
    _accountThrottle.clear();
}

void ShellThumbnailManager::evictForAccount(const QString &accountId, bool clearThrottle)
{
    if (_isShuttingDown || accountId.isEmpty()) {
        return;
    }

    ++_accountGeneration[accountId];

    for (const auto &key : _cache.keys()) {
        if (key.accountId == accountId) {
            _cache.remove(key);
        }
    }

    if (clearThrottle) {
        _accountThrottle.remove(accountId);
    }

    auto canceledWaiters = QList<DemandWaiter>{};
    for (auto i = _pendingQueue.size() - 1; i >= 0; --i) {
        if (_pendingQueue.at(i).key.accountId == accountId) {
            canceledWaiters.append(std::move(_pendingQueue[i].waiters));
            _pendingQueue.removeAt(i);
        }
    }

    auto abortedJobs = QList<QPointer<BoundedThumbnailJob>>{};
    for (auto it = _activeRequests.begin(); it != _activeRequests.end();) {
        if (it.key().accountId == accountId) {
            canceledWaiters.append(std::move(it->waiters));
            abortedJobs.append(it->job);
            it = _activeRequests.erase(it);
        } else {
            ++it;
        }
    }

    for (const auto &job : abortedJobs) {
        if (job) {
            job->disconnect(this);
            if (auto *const reply = job->reply(); reply && reply->isRunning()) {
                reply->abort();
            }
        }
    }

    for (const auto &waiter : canceledWaiters) {
        if (waiter.socket && waiter.socket->state() == QLocalSocket::ConnectedState && waiter.onComplete) {
            waiter.onComplete({});
        }
    }

    drainQueue();
}

void ShellThumbnailManager::evictForFolder(const QString &folderAlias)
{
    if (_isShuttingDown || folderAlias.isEmpty()) {
        return;
    }

    ++_folderGeneration[folderAlias];

    for (const auto &key : _cache.keys()) {
        if (key.folderAlias == folderAlias) {
            _cache.remove(key);
        }
    }

    auto canceledWaiters = QList<DemandWaiter>{};
    for (auto i = _pendingQueue.size() - 1; i >= 0; --i) {
        if (_pendingQueue.at(i).key.folderAlias == folderAlias) {
            canceledWaiters.append(std::move(_pendingQueue[i].waiters));
            _pendingQueue.removeAt(i);
        }
    }

    auto abortedJobs = QList<QPointer<BoundedThumbnailJob>>{};
    for (auto it = _activeRequests.begin(); it != _activeRequests.end();) {
        if (it.key().folderAlias == folderAlias) {
            canceledWaiters.append(std::move(it->waiters));
            abortedJobs.append(it->job);
            it = _activeRequests.erase(it);
        } else {
            ++it;
        }
    }

    for (const auto &job : abortedJobs) {
        if (job) {
            job->disconnect(this);
            if (auto *const reply = job->reply(); reply && reply->isRunning()) {
                reply->abort();
            }
        }
    }

    for (const auto &waiter : canceledWaiters) {
        if (waiter.socket && waiter.socket->state() == QLocalSocket::ConnectedState && waiter.onComplete) {
            waiter.onComplete({});
        }
    }

    drainQueue();
}

void ShellThumbnailManager::requestThumbnail(QLocalSocket *socket,
                                             const Folder *folder,
                                             const SyncJournalFileRecord &record,
                                             const QSize &size,
                                             CompletionCallback onComplete)
{
    if (_isShuttingDown || !socket || !folder || !folder->accountState() || !folder->accountState()->account() || !record.isValid() || record.isDirectory()) {
        if (onComplete) {
            onComplete({});
        }
        return;
    }

    const auto state = folder->accountState()->state();
    if (state == AccountState::SignedOut || state == AccountState::ConfigurationError) {
        if (onComplete) {
            onComplete({});
        }
        return;
    }

    if (size.width() <= 0 || size.height() <= 0 || size.width() > maxThumbnailDimension || size.height() > maxThumbnailDimension) {
        if (onComplete) {
            onComplete({});
        }
        return;
    }

    const auto numericFileId = resolveNumericFileId(folder, record);
    if (numericFileId.isEmpty()) {
        if (onComplete) {
            onComplete({});
        }
        return;
    }

    const auto accountId = folder->accountState()->account()->id();
    const auto key = ThumbnailCacheKey{accountId, folder->alias(), numericFileId, record._etag, size};
    const auto currentMs = nowMs();

    if (const auto *const cached = _cache.object(key)) {
        const auto ttlMs = cached->isNegative ? thumbnailNegativeCacheTtlMs : thumbnailCacheTtlMs;
        if (currentMs - cached->storedAtMs < ttlMs) {
            const auto dataCopy = cached->isNegative ? QByteArray{} : cached->imageData;
            if (onComplete) {
                onComplete(dataCopy);
            }
            return;
        }
        _cache.remove(key);
    }

    // Respect active server-requested 429/503 cooldown for this account (cached hits already served above).
    if (const auto throttleIt = _accountThrottle.constFind(accountId);
        throttleIt != _accountThrottle.cend() && currentMs < throttleIt->requestCooldownUntilMs) {
        if (onComplete) {
            onComplete({});
        }
        return;
    }

    enqueueDemandRequest(socket, key, record.path(), std::move(onComplete));
    drainQueue();
}

void ShellThumbnailManager::enqueueDemandRequest(QLocalSocket *socket, const ThumbnailCacheKey &key, const QString &relativePath, CompletionCallback onComplete)
{
    const auto socketPtr = QPointer<QLocalSocket>{socket};
    const auto deadlineMs = nowMs() + _requestDeadlineMs;

    if (const auto activeIt = _activeRequests.find(key); activeIt != _activeRequests.end()) {
        if (activeIt->waiters.size() >= maxCoalescedWaitersPerKey) {
            if (onComplete) {
                onComplete({});
            }
            return;
        }
        attachWaiterLifecycleHandlers(socket, key, deadlineMs);
        activeIt->waiters.append(DemandWaiter{socketPtr, std::move(onComplete), deadlineMs});
        activeIt->isDemand = true;
        return;
    }

    const auto existingIt = std::find_if(_pendingQueue.begin(), _pendingQueue.end(), [&key](const PendingRequest &entry) {
        return entry.key == key;
    });

    if (existingIt != _pendingQueue.end()) {
        if (existingIt->waiters.size() >= maxCoalescedWaitersPerKey) {
            if (onComplete) {
                onComplete({});
            }
            return;
        }
        attachWaiterLifecycleHandlers(socket, key, deadlineMs);
        existingIt->waiters.append(DemandWaiter{socketPtr, std::move(onComplete), deadlineMs});
        return;
    }

    if (_pendingQueue.size() >= _maxPendingDemandRequests) {
        pruneDeadDemandWaiters();
    }

    if (_pendingQueue.size() >= _maxPendingDemandRequests) {
        qCWarning(lcShellThumbMgr) << "Thumbnail demand queue limit reached; rejecting request for" << relativePath;
        if (onComplete) {
            onComplete({});
        }
        return;
    }

    attachWaiterLifecycleHandlers(socket, key, deadlineMs);
    _pendingQueue.append(PendingRequest{key, relativePath, {DemandWaiter{socketPtr, std::move(onComplete), deadlineMs}}});
}

void ShellThumbnailManager::attachWaiterLifecycleHandlers(QLocalSocket *socket, const ThumbnailCacheKey &key, qint64 deadlineMs)
{
    const auto socketPtr = QPointer<QLocalSocket>{socket};

    connect(socket, &QLocalSocket::disconnected, this, [this, socketPtr, key]() {
        removeWaiter(socketPtr, key, /*notifyEmpty=*/false);
    });

    const auto delayMs = qMax<qint64>(1, deadlineMs - nowMs());
    auto *const waiterTimer = new QTimer(socket);
    waiterTimer->setSingleShot(true);
    waiterTimer->setInterval(static_cast<int>(qMin<qint64>(delayMs, std::numeric_limits<int>::max())));
    connect(waiterTimer, &QTimer::timeout, this, [this, socketPtr, key]() {
        removeWaiter(socketPtr, key, /*notifyEmpty=*/true);
    });
    waiterTimer->start();
}

void ShellThumbnailManager::removeWaiter(const QPointer<QLocalSocket> &socketPtr, const ThumbnailCacheKey &key, bool notifyEmpty)
{
    if (_isShuttingDown) {
        return;
    }

    auto extractedCallbacks = QList<CompletionCallback>{};

    const auto pruneMatching = [&socketPtr, notifyEmpty, &extractedCallbacks](QList<DemandWaiter> &waiters) {
        waiters.erase(std::remove_if(waiters.begin(),
                                     waiters.end(),
                                     [&](DemandWaiter &entry) {
                                         const auto dead = !entry.socket || entry.socket->state() != QLocalSocket::ConnectedState;
                                         const auto matched = entry.socket == socketPtr;
                                         if (matched && notifyEmpty && !dead && entry.onComplete) {
                                             extractedCallbacks.append(std::move(entry.onComplete));
                                         }
                                         return dead || matched;
                                     }),
                      waiters.end());
    };

    for (auto i = qsizetype{0}; i < _pendingQueue.size(); ++i) {
        if (_pendingQueue.at(i).key == key && _pendingQueue.at(i).isDemand()) {
            pruneMatching(_pendingQueue[i].waiters);
            if (_pendingQueue.at(i).waiters.isEmpty()) {
                _pendingQueue.removeAt(i);
            }
            break;
        }
    }

    if (const auto activeIt = _activeRequests.find(key); activeIt != _activeRequests.end() && activeIt->isDemand) {
        pruneMatching(activeIt->waiters);
        if (activeIt->waiters.isEmpty() && activeIt->job) {
            if (auto *const activeReply = activeIt->job->reply(); activeReply && activeReply->isRunning()) {
                activeReply->abort();
            }
        }
    }

    for (const auto &cb : extractedCallbacks) {
        cb({});
    }
}

void ShellThumbnailManager::applyAccountThrottle(const QString &accountId, int httpStatus, const QByteArray &retryAfterHeader)
{
    if (httpStatus != 429 && httpStatus != 503) {
        return;
    }

    const auto currentMs = nowMs();
    const auto backoffMs = parseRetryAfterMs(retryAfterHeader, QDateTime::currentMSecsSinceEpoch(), defaultBackoffMs);
    auto &throttle = _accountThrottle[accountId];
    throttle.requestCooldownUntilMs = qMax(throttle.requestCooldownUntilMs, currentMs + backoffMs);
    qCInfo(lcShellThumbMgr) << "Applying thumbnail cooldown of" << backoffMs << "ms for account" << accountId << "after HTTP" << httpStatus;
}

void ShellThumbnailManager::pruneDeadDemandWaiters()
{
    for (auto i = _pendingQueue.size() - 1; i >= 0; --i) {
        auto &waiters = _pendingQueue[i].waiters;
        waiters.erase(std::remove_if(waiters.begin(),
                                     waiters.end(),
                                     [](const DemandWaiter &w) {
                                         return !w.socket || w.socket->state() != QLocalSocket::ConnectedState;
                                     }),
                      waiters.end());
        if (waiters.isEmpty()) {
            _pendingQueue.removeAt(i);
        }
    }
}

void ShellThumbnailManager::drainQueue()
{
    if (_isShuttingDown) {
        return;
    }

    const auto currentMs = nowMs();

    while (_activeRequests.size() < _maxConcurrentRequests && !_pendingQueue.isEmpty()) {
        auto request = _pendingQueue.takeFirst();
        auto liveWaiters = QList<DemandWaiter>{};

        for (auto &waiter : request.waiters) {
            if (!waiter.socket || waiter.socket->state() != QLocalSocket::ConnectedState) {
                continue;
            }
            if (waiter.deadlineMs <= currentMs) {
                if (waiter.onComplete) {
                    waiter.onComplete({});
                }
                continue;
            }
            liveWaiters.append(std::move(waiter));
        }

        if (liveWaiters.isEmpty()) {
            continue;
        }
        request.waiters = std::move(liveWaiters);

        if (const auto throttleIt = _accountThrottle.constFind(request.key.accountId);
            throttleIt != _accountThrottle.cend() && currentMs < throttleIt->requestCooldownUntilMs) {
            for (const auto &waiter : request.waiters) {
                if (waiter.socket && waiter.socket->state() == QLocalSocket::ConnectedState && waiter.onComplete) {
                    waiter.onComplete({});
                }
            }
            continue;
        }

        if (const auto activeIt = _activeRequests.find(request.key); activeIt != _activeRequests.end()) {
            for (auto &waiter : request.waiters) {
                if (activeIt->waiters.size() < maxCoalescedWaitersPerKey) {
                    activeIt->waiters.append(std::move(waiter));
                } else if (waiter.onComplete) {
                    waiter.onComplete({});
                }
            }
            activeIt->isDemand = true;
            continue;
        }

        const auto folder = FolderMan::instance()->folder(request.key.folderAlias);
        if (!folder || !folder->accountState() || !folder->accountState()->account() || folder->accountState()->account()->id() != request.key.accountId) {
            for (const auto &waiter : request.waiters) {
                if (waiter.socket && waiter.socket->state() == QLocalSocket::ConnectedState && waiter.onComplete) {
                    waiter.onComplete({});
                }
            }
            continue;
        }

        auto queryItems = QUrlQuery{};
        queryItems.addQueryItem("fileId"_L1, QString::fromUtf8(request.key.numericFileId));
        queryItems.addQueryItem("x"_L1, QString::number(request.key.size.width()));
        queryItems.addQueryItem("y"_L1, QString::number(request.key.size.height()));
        queryItems.addQueryItem("a"_L1, "true"_L1); // Keep aspect ratio
        const auto jobUrl = Utility::concatUrlPath(folder->accountState()->account()->url(), fetchThumbnailPath(), queryItems);
        auto *const job = new BoundedThumbnailJob(folder->accountState()->account(), _maxResponseBytes, this);
        // Use the transport's own inactivity timeout; individual waiter timers abort the job
        // only when the last live waiter leaves, so a late coalesced waiter with a longer budget survives.
        job->setTimeout(thumbnailNetworkInactivityTimeoutMs);

        const auto key = request.key;
        const auto requestId = ++_nextRequestId;
        const auto accountGen = _accountGeneration.value(key.accountId);
        const auto folderGen = _folderGeneration.value(key.folderAlias);
        _activeRequests.insert(key, ActiveRequest{requestId, accountGen, folderGen, QPointer<BoundedThumbnailJob>{job}, std::move(request.waiters), true});

        connect(job, &QObject::destroyed, this, [this, key, requestId]() {
            if (_isShuttingDown) {
                return;
            }
            const auto it = _activeRequests.find(key);
            if (it == _activeRequests.end() || it->requestId != requestId) {
                return;
            }
            const auto waiters = std::move(it->waiters);
            _activeRequests.erase(it);
            for (const auto &waiter : waiters) {
                if (waiter.socket && waiter.socket->state() == QLocalSocket::ConnectedState && waiter.onComplete) {
                    waiter.onComplete({});
                }
            }
            drainQueue();
        });

        connect(job, &SimpleNetworkJob::finishedSignal, this, [this, job, key, requestId](QNetworkReply *reply) {
            if (_isShuttingDown) {
                return;
            }
            const auto it = _activeRequests.find(key);
            if (it == _activeRequests.end() || it->requestId != requestId) {
                return;
            }

            const auto active = std::move(*it);
            _activeRequests.erase(it);

            // Drop late replies if account or folder was evicted while this request was in flight.
            const auto stillValidScope =
                _accountGeneration.value(key.accountId) == active.accountGeneration && _folderGeneration.value(key.folderAlias) == active.folderGeneration;

            const auto completedAtMs = nowMs();
            const auto httpStatus = reply ? reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : 0;
            const auto replyError = reply ? reply->error() : QNetworkReply::UnknownNetworkError;
            const auto contentType = reply ? reply->header(QNetworkRequest::ContentTypeHeader).toByteArray() : QByteArray{};
            const auto retryAfterHeader = reply ? reply->rawHeader("Retry-After"_ba) : QByteArray{};

            const auto hasValidImage = stillValidScope && reply && !job->isOversized() && replyError == QNetworkReply::NoError
                && contentType.startsWith("image/"_ba) && !job->responseData().isEmpty();

            if (hasValidImage) {
                const auto cacheCost = qMax<qsizetype>(1, job->responseData().size());
                if (cacheCost <= _cache.maxCost()) {
                    _cache.insert(key, new CachedThumbnail{job->responseData(), completedAtMs, false}, cacheCost);
                }
                for (const auto &waiter : active.waiters) {
                    if (waiter.socket && waiter.socket->state() == QLocalSocket::ConnectedState && waiter.onComplete) {
                        waiter.onComplete(completedAtMs < waiter.deadlineMs ? job->responseData() : QByteArray{});
                    }
                }
            } else {
                if (stillValidScope) {
                    const auto shouldNegativeCache = !job->isOversized()
                        && (httpStatus == 404
                            || (reply && replyError == QNetworkReply::NoError && (!contentType.startsWith("image/"_ba) || job->responseData().isEmpty())));
                    if (shouldNegativeCache) {
                        _cache.insert(key, new CachedThumbnail{{}, completedAtMs, true}, thumbnailNegativeCacheEntryCost);
                    }
                    if (replyError != QNetworkReply::OperationCanceledError && !job->isOversized()) {
                        applyAccountThrottle(key.accountId, httpStatus, retryAfterHeader);
                    }
                }

                for (const auto &waiter : active.waiters) {
                    if (waiter.socket && waiter.socket->state() == QLocalSocket::ConnectedState && waiter.onComplete) {
                        waiter.onComplete({});
                    }
                }
            }

            drainQueue();
        });

        job->startRequest("GET"_ba, jobUrl);
    }
}

} // namespace OCC
