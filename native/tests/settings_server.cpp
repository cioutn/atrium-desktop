#include "host_messages.h"
#include "settings.h"
#include "settings_server.h"

#include <gtest/gtest.h>
#include <windows.h>
#include <aclapi.h>

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

namespace {

namespace json = winrt::Windows::Data::Json;
namespace fs = std::filesystem;

struct TempDir {
    fs::path path;
    explicit TempDir(const wchar_t* prefix)
    {
        wchar_t base[MAX_PATH]{};
        GetTempPathW(MAX_PATH, base);
        path = fs::path(base) / (std::wstring(prefix) + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        std::error_code ec;
        fs::create_directories(path, ec);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

struct HandleCloser {
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~HandleCloser()
    {
        if (handle != INVALID_HANDLE_VALUE && handle != nullptr)
            CloseHandle(handle);
    }
    HandleCloser() = default;
    HandleCloser(const HandleCloser&) = delete;
    HandleCloser& operator=(const HandleCloser&) = delete;
};

struct LocalMemGuard {
    HLOCAL ptr = nullptr;
    ~LocalMemGuard()
    {
        if (ptr)
            LocalFree(ptr);
    }
    LocalMemGuard() = default;
    LocalMemGuard(const LocalMemGuard&) = delete;
    LocalMemGuard& operator=(const LocalMemGuard&) = delete;
};

struct WindowClassGuard {
    const wchar_t* className = nullptr;
    HINSTANCE instance = nullptr;
    bool registered = false;
    ~WindowClassGuard()
    {
        if (registered && className)
            UnregisterClassW(className, instance);
    }
    WindowClassGuard() = default;
    WindowClassGuard(const WindowClassGuard&) = delete;
    WindowClassGuard& operator=(const WindowClassGuard&) = delete;
};

struct MessageWindowGuard {
    HWND hwnd = nullptr;
    ~MessageWindowGuard()
    {
        if (hwnd) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            DestroyWindow(hwnd);
        }
    }
    MessageWindowGuard() = default;
    MessageWindowGuard(const MessageWindowGuard&) = delete;
    MessageWindowGuard& operator=(const MessageWindowGuard&) = delete;
};

std::string ReadBytes(const fs::path& p)
{
    std::ifstream in(p, std::ios::binary);
    if (!in)
        return {};
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::wstring Widen(const std::string& s)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string Narrow(const std::wstring& w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

bool WaitForServerReady(const atrium::SettingsServer& server)
{
    const ULONGLONG deadline = GetTickCount64() + 5000;
    while (!server.Ready()) {
        if (GetTickCount64() >= deadline)
            return false;
        std::this_thread::yield();
    }
    return true;
}

HANDLE ConnectTestPipe(const std::wstring& pipeName)
{
    const ULONGLONG deadline = GetTickCount64() + 5000;
    for (;;) {
        HANDLE h = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD mode = PIPE_READMODE_MESSAGE;
            if (!SetNamedPipeHandleState(h, &mode, nullptr, nullptr)) {
                CloseHandle(h);
                return INVALID_HANDLE_VALUE;
            }
            return h;
        }
        const DWORD err = GetLastError();
        if (GetTickCount64() >= deadline)
            return INVALID_HANDLE_VALUE;
        if (err == ERROR_PIPE_BUSY || err == ERROR_FILE_NOT_FOUND)
            WaitNamedPipeW(pipeName.c_str(), 100);
        else
            return INVALID_HANDLE_VALUE;
    }
}

bool Transact(HANDLE pipe, const json::JsonObject& req, json::JsonObject& out)
{
    const std::string payload = Narrow(std::wstring(req.Stringify()));
    DWORD written = 0;
    if (!WriteFile(pipe, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr) || written != payload.size())
        return false;
    std::string reply;
    std::string chunk(64 * 1024, '\0');
    for (;;) {
        DWORD read = 0;
        const bool ok = ReadFile(pipe, chunk.data(), static_cast<DWORD>(chunk.size()), &read, nullptr) != FALSE;
        const DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        if (!ok && err != ERROR_MORE_DATA)
            return false;
        reply.append(chunk.data(), read);
        if (err != ERROR_MORE_DATA)
            break;
    }
    return json::JsonObject::TryParse(Widen(reply), out);
}

struct ReadyTestState {
    bool received = false;
    bool readyWhenReceived = false;
    const atrium::SettingsServer* server = nullptr;
};

LRESULT CALLBACK ReadyTestProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == atrium::WM_ATRIUM_SERVER_READY) {
        if (auto* state = reinterpret_cast<ReadyTestState*>(GetWindowLongPtrW(h, GWLP_USERDATA))) {
            state->received = true;
            state->readyWhenReceived = state->server && state->server->Ready();
        }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

TEST(SettingsServerTest, Lifecycle)
{
    TempDir temp(L"atrium-pipe-test-");
    const fs::path cfgPath = temp.path / L"settings.json";
    atrium::Settings initial;
    initial.height = 60;
    initial.margin = 10;
    ASSERT_TRUE(atrium::SaveSettingsTo(cfgPath.wstring(), initial)) << "seed initial temp settings.json";

    const std::wstring pipeName = L"\\\\.\\pipe\\Atrium.Core.Test." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
    atrium::SettingsServer server(nullptr, initial, pipeName, cfgPath.wstring());
    ASSERT_TRUE(WaitForServerReady(server)) << "SettingsServer becomes ready on custom pipe name";

    HandleCloser client;
    client.handle = ConnectTestPipe(pipeName);
    ASSERT_NE(client.handle, INVALID_HANDLE_VALUE) << "same-user client connects to DACL-protected pipe";

    PACL dacl = nullptr;
    LocalMemGuard sd;
    EXPECT_TRUE(GetSecurityInfo(client.handle, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd.ptr) == ERROR_SUCCESS &&
                dacl != nullptr)
        << "pipe object has an explicit DACL";

    json::JsonObject getReq;
    getReq.SetNamedValue(L"op", json::JsonValue::CreateStringValue(L"get"));
    json::JsonObject state{nullptr};
    ASSERT_TRUE(Transact(client.handle, getReq, state)) << "get request succeeds";
    EXPECT_EQ(state.GetNamedString(L"op", L""), L"state") << "get returns state";
    EXPECT_EQ(state.GetNamedNumber(L"protocol", 0), 1) << "get returns protocol 1";
    const std::wstring instanceId(state.GetNamedString(L"instanceId", L""));
    EXPECT_FALSE(instanceId.empty()) << "get returns non-empty instanceId";
    EXPECT_EQ(state.GetNamedNumber(L"revision", 0), 1) << "get returns initial revision 1";
    EXPECT_EQ(state.GetNamedString(L"path", L""), cfgPath.wstring()) << "get returns configured settings path";

    json::JsonObject query, capability{nullptr};
    query.SetNamedValue(L"op", json::JsonValue::CreateStringValue(L"remote-glass"));
    ASSERT_TRUE(Transact(client.handle, query, capability));
    EXPECT_EQ(capability.GetNamedString(L"op"), L"remote-glass");
    EXPECT_GE(capability.GetNamedNumber(L"available"), 0);
    EXPECT_LE(capability.GetNamedNumber(L"available"), capability.GetNamedNumber(L"total"));

    json::JsonObject commitPatch;
    commitPatch.SetNamedValue(L"height", json::JsonValue::CreateNumberValue(72));
    json::JsonObject commitReq;
    commitReq.SetNamedValue(L"op", json::JsonValue::CreateStringValue(L"commit"));
    commitReq.SetNamedValue(L"instanceId", json::JsonValue::CreateStringValue(instanceId));
    commitReq.SetNamedValue(L"expectedRevision", json::JsonValue::CreateNumberValue(1));
    commitReq.SetNamedValue(L"settings", commitPatch);
    json::JsonObject commitOk{nullptr};
    ASSERT_TRUE(Transact(client.handle, commitReq, commitOk)) << "matching commit succeeds";
    EXPECT_TRUE(commitOk.GetNamedString(L"op", L"") == L"ok" && commitOk.GetNamedString(L"instanceId", L"") == instanceId &&
                commitOk.GetNamedNumber(L"revision", 0) == 2)
        << "commit returns ok and advances revision to 2";
    EXPECT_EQ(atrium::LoadSettingsFrom(cfgPath.wstring()).height, 72) << "commit persisted height 72 to temp file";
    const std::string savedBytes = ReadBytes(cfgPath);

    json::JsonObject stalePatch;
    stalePatch.SetNamedValue(L"height", json::JsonValue::CreateNumberValue(88));
    json::JsonObject staleReq;
    staleReq.SetNamedValue(L"op", json::JsonValue::CreateStringValue(L"commit"));
    staleReq.SetNamedValue(L"instanceId", json::JsonValue::CreateStringValue(instanceId));
    staleReq.SetNamedValue(L"expectedRevision", json::JsonValue::CreateNumberValue(1));
    staleReq.SetNamedValue(L"settings", stalePatch);
    json::JsonObject conflict1{nullptr};
    ASSERT_TRUE(Transact(client.handle, staleReq, conflict1)) << "stale expectedRevision commit returns reply";
    EXPECT_TRUE(conflict1.GetNamedString(L"op", L"") == L"conflict" && conflict1.GetNamedString(L"instanceId", L"") == instanceId &&
                conflict1.GetNamedNumber(L"revision", 0) == 2 && conflict1.GetNamedString(L"message", L"") == L"settings changed since last read" &&
                conflict1.GetNamedObject(L"saved").GetNamedNumber(L"height", 0) == 72)
        << "stale expectedRevision returns conflict with latest snapshot";
    EXPECT_EQ(ReadBytes(cfgPath), savedBytes) << "stale expectedRevision conflict does not overwrite settings file";

    json::JsonObject wrongInstReq;
    wrongInstReq.SetNamedValue(L"op", json::JsonValue::CreateStringValue(L"commit"));
    wrongInstReq.SetNamedValue(L"instanceId", json::JsonValue::CreateStringValue(L"wrong-instance-id"));
    wrongInstReq.SetNamedValue(L"expectedRevision", json::JsonValue::CreateNumberValue(2));
    wrongInstReq.SetNamedValue(L"settings", stalePatch);
    json::JsonObject conflict2{nullptr};
    ASSERT_TRUE(Transact(client.handle, wrongInstReq, conflict2)) << "wrong instanceId commit returns reply";
    EXPECT_TRUE(conflict2.GetNamedString(L"op", L"") == L"conflict" && conflict2.GetNamedNumber(L"revision", 0) == 2) << "wrong instanceId returns conflict";
    EXPECT_EQ(ReadBytes(cfgPath), savedBytes) << "wrong instanceId conflict does not overwrite settings file";

    EXPECT_TRUE(server.Modify([](atrium::Settings& s) { s.margin = 24; })) << "Modify() saves and succeeds";
    json::JsonObject afterModify{nullptr};
    ASSERT_TRUE(Transact(client.handle, getReq, afterModify)) << "get after Modify succeeds";
    EXPECT_TRUE(afterModify.GetNamedNumber(L"revision", 0) == 3 && afterModify.GetNamedObject(L"saved").GetNamedNumber(L"margin", 0) == 24 &&
                afterModify.GetNamedObject(L"current").GetNamedNumber(L"margin", 0) == 24)
        << "Modify() advances revision to 3 and updates saved/current";

    json::JsonObject legacyPatch;
    legacyPatch.SetNamedValue(L"height", json::JsonValue::CreateNumberValue(64));
    json::JsonObject legacyReq;
    legacyReq.SetNamedValue(L"op", json::JsonValue::CreateStringValue(L"commit"));
    legacyReq.SetNamedValue(L"settings", legacyPatch);
    json::JsonObject legacyOk{nullptr};
    ASSERT_TRUE(Transact(client.handle, legacyReq, legacyOk)) << "legacy commit without instanceId/expectedRevision succeeds";
    EXPECT_TRUE(legacyOk.GetNamedString(L"op", L"") == L"ok" && legacyOk.GetNamedNumber(L"revision", 0) == 4 && server.Current().height == 64)
        << "legacy commit advances revision to 4 and updates current";
}

TEST(SettingsServerTest, PostsReadyMessage)
{
    TempDir temp(L"atrium-ready-test-");
    const fs::path cfgPath = temp.path / L"settings.json";
    atrium::Settings initial;
    ASSERT_TRUE(atrium::SaveSettingsTo(cfgPath.wstring(), initial)) << "seed initial temp settings.json for ready message test";

    const HINSTANCE instance = GetModuleHandleW(nullptr);
    constexpr wchar_t kClassName[] = L"AtriumSettingsReadyTest";
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = ReadyTestProc;
    wc.hInstance = instance;
    wc.lpszClassName = kClassName;
    WindowClassGuard classGuard;
    classGuard.className = kClassName;
    classGuard.instance = instance;
    classGuard.registered = RegisterClassExW(&wc) != 0;

    MessageWindowGuard windowGuard;
    windowGuard.hwnd = CreateWindowExW(0, kClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
    ASSERT_NE(windowGuard.hwnd, nullptr) << "creates message-only host window for ready handshake test";

    ReadyTestState state;
    SetWindowLongPtrW(windowGuard.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&state));
    {
        const std::wstring pipeName =
            L"\\\\.\\pipe\\Atrium.Core.ReadyTest." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
        atrium::SettingsServer server(windowGuard.hwnd, initial, pipeName, cfgPath.wstring());
        state.server = &server;

        const ULONGLONG deadline = GetTickCount64() + 5000;
        while (!state.received) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (state.received)
                break;
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline)
                break;
            MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(deadline - now), QS_ALLINPUT);
        }
    }

    EXPECT_TRUE(state.received) << "SettingsServer posts WM_ATRIUM_SERVER_READY to host window";
    EXPECT_TRUE(state.readyWhenReceived) << "SettingsServer::Ready() is true when WM_ATRIUM_SERVER_READY arrives";
}

} // namespace
