/*
 * SPDX-FileCopyrightText: 2024 Nextcloud GmbH and Nextcloud contributors
 * SPDX-FileCopyrightText: 2015 ownCloud GmbH
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "NCClientInterface.h"

#include "CommunicationSocket.h"
#include "StringUtil.h"

#include <shlobj.h>

#include <Strsafe.h>

#include <algorithm>
#include <iostream>
#include <sstream>
#include <iterator>
#include <unordered_set>

using namespace std;

namespace
{
constexpr auto contextMenuPipeWaitTimeoutMs = DWORD{250};
constexpr auto sendRequestPipeWaitTimeoutMs = DWORD{1000};
constexpr auto pollSleepIntervalMs = DWORD{50};
constexpr auto noReplyMaxPollIterations = 20;
constexpr auto replyMaxPollIterations = 200;
}

NCClientInterface::ContextMenuInfo NCClientInterface::FetchInfo(const std::wstring &files)
{
    return FetchInfo(files, CommunicationSocket::DefaultPipePath());
}

NCClientInterface::ContextMenuInfo NCClientInterface::FetchInfo(const std::wstring &files, const std::wstring &pipeName)
{
    auto socket = CommunicationSocket{};
    if (!WaitNamedPipe(pipeName.data(), contextMenuPipeWaitTimeoutMs)) {
        return {};
    }
    if (!socket.Connect(pipeName)) {
        return {};
    }
    if (!socket.SendMsg(L"GET_STRINGS:CONTEXT_MENU_TITLE\n") || !socket.SendMsg((L"GET_MENU_ITEMS:" + files + L"\n").data())) {
        return {};
    }

    auto info = ContextMenuInfo{};
    auto response = std::wstring{};
    auto sleptCount = 0;
    auto receivedReplyFromDesktopClient = false;
    while (socket.IsConnected()
           && ((!receivedReplyFromDesktopClient && sleptCount < noReplyMaxPollIterations)
               || (receivedReplyFromDesktopClient && sleptCount < replyMaxPollIterations))) {
        if (socket.ReadLine(&response)) {
            if (StringUtil::begins_with(response, wstring(L"REGISTER_PATH:"))) {
                wstring responsePath = response.substr(14); // length of REGISTER_PATH
                info.watchedDirectories.push_back(responsePath);
            } else if (StringUtil::begins_with(response, wstring(L"STRING:"))) {
                wstring stringName, stringValue;
                if (!StringUtil::extractChunks(response, stringName, stringValue)) {
                    continue;
                }
                if (stringName == L"CONTEXT_MENU_TITLE") {
                    info.contextMenuTitle = move(stringValue);
                }
            } else if (StringUtil::begins_with(response, wstring(L"MENU_ITEM:"))) {
                wstring commandName, flags, title;
                if (!StringUtil::extractChunks(response, commandName, flags, title)) {
                    continue;
                }
                info.menuItems.push_back({commandName, flags, title});
            } else if (StringUtil::begins_with(response, wstring(L"GET_MENU_ITEMS:BEGIN"))) {
                receivedReplyFromDesktopClient = true;
                continue;
            } else if (StringUtil::begins_with(response, wstring(L"GET_MENU_ITEMS:END"))) {
                break; // Stop once we completely received the last sent request
            }
        } else {
            if (!socket.IsConnected()) {
                break;
            }
            Sleep(pollSleepIntervalMs);
            ++sleptCount;
        }
    }
    return info;
}

void NCClientInterface::SendRequest(const wchar_t *verb, const std::wstring &path)
{
    SendRequest(verb, path, CommunicationSocket::DefaultPipePath());
}

void NCClientInterface::SendRequest(const wchar_t *verb, const std::wstring &path, const std::wstring &pipeName)
{
    auto socket = CommunicationSocket{};
    if (!WaitNamedPipe(pipeName.data(), sendRequestPipeWaitTimeoutMs)) {
        return;
    }
    if (!socket.Connect(pipeName)) {
        return;
    }

    socket.SendMsg((verb + (L":" + path + L"\n")).data());
}
