/*
 * SPDX-FileCopyrightText: 2026 Nextcloud GmbH and Nextcloud contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifdef NEXTCLOUD_TEST_WIN_SHELLEXT
// CommunicationSocket.h includes <WinSock2.h>, which must precede <windows.h> pulled in by Qt/OCC headers.
#include "CommunicationSocket.h"
#include "NCClientInterface.h"
#endif

#include "configfile.h"
#include "folderman.h"
#include "socketapi/socketapi.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QLocalServer>
#include <QLocalSocket>
#include <QSignalBlocker>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUuid>
#include <QtTest>
#include <algorithm>
#include <memory>
#include <thread>
#include <vector>

using namespace Qt::StringLiterals;
using namespace OCC;

namespace
{
constexpr auto testTimeoutMs = 3000;
constexpr auto brokenPipeBailoutCeilingMs = 400;
constexpr auto burstClientCount = 6;

QString uniqueSocketPath(const QTemporaryDir &tempDir)
{
    const auto token = QUuid::createUuid().toString(QUuid::Id128);
#ifdef Q_OS_WIN
    Q_UNUSED(tempDir)
    return QString{R"(\\.\pipe\nextcloud-socketapi-test-)"_L1 + token};
#else
    return QString{tempDir.path() + "/socket-"_L1 + token};
#endif
}
}

class TestSocketApi : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        QStandardPaths::setTestModeEnabled(true);
        QVERIFY(_confDir.isValid());
        ConfigFile::setConfDir(_confDir.path());
        QVERIFY(FolderMan::instance() != nullptr);
    }

    void testBurstConnectionsAndPreBufferedCommands()
    {
        auto tempDir = QTemporaryDir{};
        QVERIFY(tempDir.isValid());
        const auto pipePath = uniqueSocketPath(tempDir);

        auto socketApi = SocketApi{pipePath};
        QCOMPARE(socketApi.socketPath(), pipePath);

        // Hold back newConnection() notifications while multiple clients connect and write
        // commands so all sockets queue inside QLocalServer::pendingConnections with pre-buffered
        // bytes, then deliver a single newConnection() emission.
        auto clients = std::vector<std::unique_ptr<QLocalSocket>>{};
        clients.reserve(burstClientCount);
        auto replies = std::vector<QByteArray>(burstClientCount);

        const auto requestPayload = QByteArray{"GET_STRINGS:CONTEXT_MENU_TITLE\nGET_MENU_ITEMS:C:/nonexistent/file.txt\n"};
        {
            const auto blocker = QSignalBlocker{&socketApi._localServer};
            for (auto i = 0; i < burstClientCount; ++i) {
                auto client = std::make_unique<QLocalSocket>();
                connect(client.get(), &QLocalSocket::readyRead, this, [&replies, i, raw = client.get()]() {
                    replies[static_cast<size_t>(i)].append(raw->readAll());
                });
                client->connectToServer(pipePath);
                QTRY_COMPARE_WITH_TIMEOUT(client->state(), QLocalSocket::ConnectedState, testTimeoutMs);
                QCOMPARE(client->write(requestPayload), requestPayload.size());
                QTRY_COMPARE_WITH_TIMEOUT(client->bytesToWrite(), qint64{0}, testTimeoutMs);
                clients.push_back(std::move(client));
            }
            QTest::qWait(50);
        }
        Q_EMIT socketApi._localServer.newConnection();

        // Every client in the burst must be drained from pendingConnections and receive its full
        // reply without ASSERT(socket->readAll().isEmpty()) discarding pre-buffered bytes.
        QTRY_VERIFY_WITH_TIMEOUT(std::all_of(replies.cbegin(),
                                             replies.cend(),
                                             [](const QByteArray &reply) {
                                                 return reply.contains("STRING:CONTEXT_MENU_TITLE:") && reply.contains("GET_MENU_ITEMS:BEGIN")
                                                     && reply.contains("GET_MENU_ITEMS:END");
                                             }),
                                 testTimeoutMs);

        // Disconnect burst clients and confirm a subsequent client is not shifted behind dead peers.
        for (auto &client : clients) {
            client->disconnectFromServer();
        }
        QTRY_COMPARE_WITH_TIMEOUT(socketApi._listeners.size(), 0, testTimeoutMs);

        auto followUp = QLocalSocket{};
        auto followUpReply = QByteArray{};
        connect(&followUp, &QLocalSocket::readyRead, this, [&followUp, &followUpReply]() {
            followUpReply.append(followUp.readAll());
        });
        followUp.connectToServer(pipePath);
        QTRY_COMPARE_WITH_TIMEOUT(followUp.state(), QLocalSocket::ConnectedState, testTimeoutMs);
        QCOMPARE(followUp.write(requestPayload), requestPayload.size());
        QTRY_VERIFY_WITH_TIMEOUT(followUpReply.contains("GET_MENU_ITEMS:END"), testTimeoutMs);
        followUp.disconnectFromServer();
        QTRY_COMPARE_WITH_TIMEOUT(socketApi._listeners.size(), 0, testTimeoutMs);
    }

    void testDisconnectedPeersDoNotLeakAndFireAndForgetCommandsExecute()
    {
        auto tempDir = QTemporaryDir{};
        QVERIFY(tempDir.isValid());
        const auto pipePath = uniqueSocketPath(tempDir);

        auto socketApi = SocketApi{pipePath};
        auto activitySpy = QSignalSpy{&socketApi, &SocketApi::fileActivityCommandReceived};

        // Queue a silent-disconnect peer and a fire-and-forget peer (like NCClientInterface::SendRequest)
        // inside pendingConnections before slotNewConnection() drains them.
        {
            const auto blocker = QSignalBlocker{&socketApi._localServer};

            auto silentPeer = QLocalSocket{};
            silentPeer.connectToServer(pipePath);
            QTRY_COMPARE_WITH_TIMEOUT(silentPeer.state(), QLocalSocket::ConnectedState, testTimeoutMs);
            silentPeer.abort();

            auto fireAndForget = QLocalSocket{};
            fireAndForget.connectToServer(pipePath);
            QTRY_COMPARE_WITH_TIMEOUT(fireAndForget.state(), QLocalSocket::ConnectedState, testTimeoutMs);
            const auto cmd = QByteArray{"ACTIVITY:C:/example/report.pdf\n"};
            QCOMPARE(fireAndForget.write(cmd), cmd.size());
            QTRY_COMPARE_WITH_TIMEOUT(fireAndForget.bytesToWrite(), qint64{0}, testTimeoutMs);
            fireAndForget.disconnectFromServer();

            QTest::qWait(50);
        }
        Q_EMIT socketApi._localServer.newConnection();

        QTRY_COMPARE_WITH_TIMEOUT(activitySpy.count(), 1, testTimeoutMs);
        QCOMPARE(activitySpy.at(0).at(0).toString(), "C:/example/report.pdf"_L1);
        QTRY_COMPARE_WITH_TIMEOUT(socketApi._listeners.size(), 0, testTimeoutMs);

        // Broadcasting after a peer drops must prune dead sockets cleanly without iterator invalidation.
        auto livePeer = QLocalSocket{};
        livePeer.connectToServer(pipePath);
        QTRY_COMPARE_WITH_TIMEOUT(livePeer.state(), QLocalSocket::ConnectedState, testTimeoutMs);
        QTRY_COMPARE_WITH_TIMEOUT(socketApi._listeners.size(), 1, testTimeoutMs);

        livePeer.abort();
        socketApi.broadcastMessage("UPDATE_VIEW:C:/example"_L1);
        QTRY_COMPARE_WITH_TIMEOUT(socketApi._listeners.size(), 0, testTimeoutMs);
    }

    void testSafeDestructionWithConnectedClients()
    {
        auto tempDir = QTemporaryDir{};
        QVERIFY(tempDir.isValid());
        const auto pipePath = uniqueSocketPath(tempDir);

        auto socketApi = std::make_unique<SocketApi>(pipePath);

        auto clients = std::vector<std::unique_ptr<QLocalSocket>>{};
        for (auto i = 0; i < 3; ++i) {
            auto client = std::make_unique<QLocalSocket>();
            client->connectToServer(pipePath);
            QTRY_COMPARE_WITH_TIMEOUT(client->state(), QLocalSocket::ConnectedState, testTimeoutMs);
            clients.push_back(std::move(client));
        }
        QTRY_COMPARE_WITH_TIMEOUT(socketApi->_listeners.size(), 3, testTimeoutMs);

        // Destroying SocketApi while accepted sockets are live must not touch torn-down state.
        socketApi.reset();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
        for (auto &client : clients) {
            client->abort();
        }
    }

#ifdef NEXTCLOUD_TEST_WIN_SHELLEXT
    void testWindowsContextMenuClientAndPipeHardening()
    {
        // 1. DefaultPipePath() must not contain an embedded NUL terminator from GetUserName().
        const auto defaultPipe = CommunicationSocket::DefaultPipePath();
        QVERIFY(!defaultPipe.empty());
        QVERIFY(defaultPipe.rfind(LR"(\\.\pipe\)", 0) == 0);
        QCOMPARE(defaultPipe.find(L'\0'), std::wstring::npos);

        auto tempDir = QTemporaryDir{};
        QVERIFY(tempDir.isValid());
        const auto pipePath = uniqueSocketPath(tempDir);
        const auto pipePathWide = pipePath.toStdWString();

        // 2. NCClientInterface::FetchInfo() must succeed immediately even after a burst of stale peers.
        {
            auto socketApi = SocketApi{pipePath};
            auto activitySpy = QSignalSpy{&socketApi, &SocketApi::fileActivityCommandReceived};

            {
                const auto blocker = QSignalBlocker{&socketApi._localServer};
                for (auto i = 0; i < 4; ++i) {
                    auto stale = QLocalSocket{};
                    stale.connectToServer(pipePath);
                    QTRY_COMPARE_WITH_TIMEOUT(stale.state(), QLocalSocket::ConnectedState, testTimeoutMs);
                    stale.abort();
                }
                QTest::qWait(50);
            }
            Q_EMIT socketApi._localServer.newConnection();

            auto info = NCClientInterface::ContextMenuInfo{};
            auto loop = QEventLoop{};
            auto elapsedMs = qint64{0};
            auto worker = std::thread{[&]() {
                auto timer = QElapsedTimer{};
                timer.start();
                info = NCClientInterface::FetchInfo(LR"(C:\Windows\notepad.exe)", pipePathWide);
                elapsedMs = timer.elapsed();
                QMetaObject::invokeMethod(&loop, &QEventLoop::quit, Qt::QueuedConnection);
            }};
            loop.exec();
            worker.join();

            QVERIFY(!info.contextMenuTitle.empty());
            QVERIFY2(elapsedMs < testTimeoutMs, qPrintable(QStringLiteral("FetchInfo took %1 ms").arg(elapsedMs)));

            // Fire-and-forget SendRequest must deliver the command and leave zero leaked listeners.
            auto sendLoop = QEventLoop{};
            auto sendWorker = std::thread{[&]() {
                NCClientInterface::SendRequest(L"ACTIVITY", LR"(C:\Windows\notepad.exe)", pipePathWide);
                QMetaObject::invokeMethod(&sendLoop, &QEventLoop::quit, Qt::QueuedConnection);
            }};
            sendLoop.exec();
            sendWorker.join();

            QTRY_COMPARE_WITH_TIMEOUT(activitySpy.count(), 1, testTimeoutMs);
            QTRY_COMPARE_WITH_TIMEOUT(socketApi._listeners.size(), 0, testTimeoutMs);
        }

        // 3. When the server drops the pipe immediately, FetchInfo() must bail out right away
        // instead of sleeping for 20 x 50 ms (~1.24 s) on Explorer's UI thread.
        {
            const auto dropPipePath = uniqueSocketPath(tempDir);
            const auto dropPipeWide = dropPipePath.toStdWString();

            auto dropServer = QLocalServer{};
            QVERIFY(dropServer.listen(dropPipePath));
            connect(&dropServer, &QLocalServer::newConnection, &dropServer, [&dropServer]() {
                while (auto *const incoming = dropServer.nextPendingConnection()) {
                    incoming->abort();
                    incoming->deleteLater();
                }
            });

            auto info = NCClientInterface::ContextMenuInfo{};
            auto loop = QEventLoop{};
            auto elapsedMs = qint64{0};
            auto worker = std::thread{[&]() {
                auto timer = QElapsedTimer{};
                timer.start();
                info = NCClientInterface::FetchInfo(LR"(C:\Windows\notepad.exe)", dropPipeWide);
                elapsedMs = timer.elapsed();
                QMetaObject::invokeMethod(&loop, &QEventLoop::quit, Qt::QueuedConnection);
            }};
            loop.exec();
            worker.join();

            QVERIFY(info.menuItems.empty());
            QVERIFY2(elapsedMs < brokenPipeBailoutCeilingMs,
                     qPrintable(QStringLiteral("FetchInfo did not bail out immediately on broken pipe: %1 ms").arg(elapsedMs)));
        }
    }
#endif

private:
    QTemporaryDir _confDir;
};

QTEST_GUILESS_MAIN(TestSocketApi)
#include "testsocketapi.moc"
