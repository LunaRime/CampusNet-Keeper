#include "tray/TrayIcon.h"
#include "sys/SingleInstance.h"
#include "core/Log.h"
#include "core/LastExit.h"
#include "core/Paths.h"
#include "core/Version.h"
#include "core/NetworkChange.h"
#include "ipc/DaemonCommands.h"
#include "ipc/PipeServer.h"
#include "ui_host/Hostfxr.h"
#include "ui_host/PayloadExtract.h"
#include <shellapi.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace cnk {

namespace {

// 注意：窗口类名使用 sys/SingleInstance.h 导出的 kHiddenWindowClass——
// 第二实例的 NotifyExistingInstance 依赖 FindWindowW 找到本窗口，两处必须一致
constexpr UINT kTrayCallbackMsg = WM_APP + 1;   // 已与 kMsgShowUiRequest(+100) 错开
constexpr UINT kTimerId = 1;
constexpr UINT kTimerIntervalMs = 500;

// 应用图标资源 id：必须与 src/native/app.rc 的 `#define IDI_APPICON` 一致
constexpr int kAppIconResourceId = 101;
constexpr int kStateCount = 8;   // RunState 目前 7 个，留一个余量

enum MenuId {
    kMenuStatus = 1,
    kMenuVersion = 2,
    kMenuOpenUi = 3,
    kMenuReconnect = 4,
    kMenuTogglePause = 5,
    kMenuOpenLog = 6,
    kMenuQuit = 7,
};

// Utf8ToWide 用 cnk 命名空间里的公共实现（ui_host/PayloadExtract.h），这里不再重复定义
void OpenPathInExplorer(const std::string& path) {
    ShellExecuteW(nullptr, L"open", Utf8ToWide(path).c_str(),
                  nullptr, nullptr, SW_SHOWNORMAL);
}

// ---------------------------------------------------------------- 托盘图标

// 状态徽标颜色：与 DESIGN.md v2 的语义令牌一一对应
//（成功绿 CnkSuccess / 信息蓝 CnkInfo / 危险红 CnkDanger / 警告琥珀 CnkWarning / 中性灰 CnkOffline）
COLORREF BadgeColor(RunState s) {
    switch (s) {
        case RunState::Online: return RGB(0x16, 0xA3, 0x4A);
        case RunState::Probing:
        case RunState::PortalDetected:
        case RunState::Authenticating: return RGB(0x25, 0x63, 0xEB);
        case RunState::AuthFailed: return RGB(0xDC, 0x26, 0x26);
        case RunState::NotCampusNetwork: return RGB(0xD9, 0x77, 0x06);  // v2：非校园网是警告，不是错误
        case RunState::Disconnected:
        default: return RGB(0x6B, 0x72, 0x80);
    }
}

// tooltip 形如「CampusNet-Keeper — <调度器消息>」，菜单状态行只需要后半段；
// 放全名会让菜单项又长又重复，还容易把菜单撑出屏幕。
std::wstring StripTooltipPrefix(const std::wstring& tip) {
    static const std::wstring kPrefix = L"CampusNet-Keeper — ";
    if (tip.rfind(kPrefix, 0) == 0) return tip.substr(kPrefix.size());
    return tip;
}

// 从本 exe 资源加载应用图标；资源缺失（例如测试程序没编进 app.rc）时回退系统图标
HICON LoadAppIcon(HINSTANCE hinst, int size) {
    HICON icon = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(kAppIconResourceId),
                                   IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
    if (!icon) {
        icon = (HICON)LoadImageW(nullptr, IDI_APPLICATION, IMAGE_ICON, size, size,
                                 LR_DEFAULTCOLOR | LR_SHARED);
    }
    return icon;
}

// 合成"应用图标 + 右下角状态圆点"的托盘图标。
// 为什么手写像素而不是用 GDI 画圆：GDI 往 32bpp DIB 上画**不会补 alpha**，
// 画出来的圆点在托盘里会变透明（经典坑）。这里逐像素写 ARGB，并给圆点加 1px 深色
// 描边，保证在深/浅任务栏上都有边界感。
HICON ComposeStateIcon(HICON base, COLORREF color, int size) {
    if (!base || size <= 0) return nullptr;

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = size;
    bi.bmiHeader.biHeight = -size;   // 负高度 = 自上而下，行序与直觉一致
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    if (!screen) return nullptr;
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP color_bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!mem || !color_bmp || !bits) {
        if (color_bmp) DeleteObject(color_bmp);
        if (mem) DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        return nullptr;
    }
    HGDIOBJ old = SelectObject(mem, color_bmp);
    std::memset(bits, 0, (size_t)size * (size_t)size * 4u);
    DrawIconEx(mem, 0, 0, base, size, size, 0, nullptr, DI_NORMAL);
    SelectObject(mem, old);

    auto* px = static_cast<uint32_t*>(bits);
    const int r = std::max(3, size / 3);      // 徽标半径
    const int cx = size - r - 1;
    const int cy = size - r - 1;
    const uint8_t cr = GetRValue(color);
    const uint8_t cg = GetGValue(color);
    const uint8_t cb = GetBValue(color);
    const int r_in = std::max(1, r - 1);      // 描边内圈
    for (int y = cy - r; y <= cy + r; ++y) {
        for (int x = cx - r; x <= cx + r; ++x) {
            if (x < 0 || y < 0 || x >= size || y >= size) continue;
            const int dx = x - cx;
            const int dy = y - cy;
            const int d2 = dx * dx + dy * dy;
            uint32_t argb = 0;
            if (d2 <= r_in * r_in) {
                argb = 0xFF000000u | ((uint32_t)cr << 16) | ((uint32_t)cg << 8) | cb;
            } else if (d2 <= r * r) {
                argb = 0xFF1F1F1Fu;           // 深色描边：浅色任务栏上也看得见边界
            } else {
                continue;
            }
            px[(size_t)y * size + x] = argb;
        }
    }

    // 32bpp 图标靠 alpha 通道；mask 全 0（不透明）即可，现代 shell 不看 mask
    std::vector<uint8_t> mask_bits((size_t)(((size + 15) / 16) * 2) * (size_t)size, 0);
    HBITMAP mask = CreateBitmap(size, size, 1, 1, mask_bits.data());
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = color_bmp;
    ii.hbmMask = mask;
    HICON icon = CreateIconIndirect(&ii);

    DeleteObject(color_bmp);
    if (mask) DeleteObject(mask);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return icon;
}

}  // namespace

HICON TrayIcon::IconForState(RunState s) {
    const int idx = (int)s;
    if (idx < 0 || idx >= kStateCount) return app_icon_;
    if (!state_icons_[idx]) {
        state_icons_[idx] = ComposeStateIcon(app_icon_, BadgeColor(s),
                                             GetSystemMetrics(SM_CXSMICON));
    }
    return state_icons_[idx] ? state_icons_[idx] : app_icon_;
}

void TrayIcon::DestroyIcons() {
    for (auto& icon : state_icons_) {
        if (icon) {
            DestroyIcon(icon);
            icon = nullptr;
        }
    }
    if (app_icon_) {
        DestroyIcon(app_icon_);
        app_icon_ = nullptr;
    }
}

TrayIcon::~TrayIcon() { DestroyIcons(); }

LRESULT CALLBACK TrayIcon::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    TrayIcon* self = (TrayIcon*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
        auto* cs = (CREATESTRUCTW*)lp;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (!self) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case kTrayCallbackMsg:
            self->OnTrayMessage(lp);
            return 0;
        case kMsgShowUiRequest:
            if (self->on_open_ui_) self->on_open_ui_();
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case kMenuOpenUi:      if (self->on_open_ui_) self->on_open_ui_(); break;
                case kMenuReconnect:   if (self->on_reconnect_) self->on_reconnect_(); break;
                case kMenuTogglePause: if (self->on_toggle_pause_) self->on_toggle_pause_(); break;
                case kMenuOpenLog:     if (self->on_open_log_) self->on_open_log_(); break;
                case kMenuQuit:        if (self->on_quit_) self->on_quit_(); break;
            }
            return 0;
        // 退出来历：这三条路径此前都静默地走到 WM_DESTROY，事后完全分不清是谁关的。
        // 先**只记来源**，再让窗口照常销毁（WM_DESTROY → PostQuitMessage）。
        case WM_CLOSE:
            self->SetQuitReason("外部 WM_CLOSE（脚本或其它程序请求关闭窗口）");
            DestroyWindow(hwnd);
            return 0;
        case WM_QUERYENDSESSION:
            self->SetQuitReason("系统会话结束：注销或关机（WM_QUERYENDSESSION）");
            return TRUE;
        case WM_ENDSESSION:
            self->SetQuitReason(wp ? "系统会话结束：注销或关机（WM_ENDSESSION）"
                                   : "系统会话结束被取消（WM_ENDSESSION=FALSE）");
            return 0;
        case WM_DESTROY:
            // 走到这里却没有来源 = 既不是托盘菜单、也不是 WM_CLOSE/关机，
            // 如实记录为"来源不明"，绝不留空白（空白正是以前查不出原因的根源）
            if (self->quit_reason_.empty())
                self->SetQuitReason("窗口销毁（WM_DESTROY，来源不明）");
            LogInfo("退出请求来源：" + self->quit_reason_);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void TrayIcon::SetQuitReason(const std::string& r) {
    // 只认第一次：托盘菜单已设了来源后，随后的 WM_DESTROY 不能把它覆盖掉
    if (quit_reason_.empty() && !r.empty()) quit_reason_ = r;
}

bool TrayIcon::Create(HINSTANCE hinst, const char* tooltip) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hinst;
    wc.lpszClassName = kHiddenWindowClass;
    RegisterClassExW(&wc);   // 已注册时返回 0，可忽略

    // 托盘/任务栏用**应用自己的图标**（exe 资源 IDI_APPICON），不再用 Windows 通用图标
    const int icon_size = GetSystemMetrics(SM_CXSMICON);
    app_icon_ = LoadAppIcon(hinst, icon_size > 0 ? icon_size : 16);
    if (app_icon_) {
        LogInfo("托盘图标：应用图标 IDI_APPICON（" + std::to_string(icon_size) + "px，按状态合成徽标）");
    } else {
        LogWarn("加载应用图标失败（app.rc 里的 IDI_APPICON？），托盘将用系统默认图标");
    }

    hwnd_ = CreateWindowExW(0, kHiddenWindowClass, L"CampusNetKeeper",
                            0, 0, 0, 0, 0, nullptr, nullptr, hinst, this);
    if (!hwnd_) return false;

    // 放行跨完整性级别的「弹 UI 请求」：提权启动或未来服务化时，
    // 第二实例的 PostMessage 会被 UIPI 静默拦截（FindWindow 不受影响，故障隐蔽）
    if (!ChangeWindowMessageFilterEx(hwnd_, kMsgShowUiRequest, MSGFLT_ALLOW, nullptr)) {
        LogWarn("放行 UI 请求消息失败（跨权限场景下第二实例的唤起可能不生效）");
    }

    nid_.cbSize = sizeof(nid_);
    nid_.hWnd = hwnd_;
    nid_.uID = 1;
    nid_.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid_.uCallbackMessage = kTrayCallbackMsg;
    nid_.hIcon = IconForState(RunState::Disconnected);
    last_tooltip_ = Utf8ToWide(tooltip);
    wcsncpy_s(nid_.szTip, last_tooltip_.c_str(), _TRUNCATE);

    created_ = Shell_NotifyIconW(NIM_ADD, &nid_) != FALSE;
    return created_;
}

void TrayIcon::Destroy() {
    if (created_) {
        Shell_NotifyIconW(NIM_DELETE, &nid_);
        created_ = false;
    }
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    DestroyIcons();
}

void TrayIcon::SetState(RunState state, const std::string& tooltip) {
    state_ = state;
    last_tooltip_ = Utf8ToWide(tooltip);
    if (!created_) return;
    nid_.hIcon = IconForState(state);
    wcsncpy_s(nid_.szTip, last_tooltip_.c_str(), _TRUNCATE);
    nid_.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &nid_);
}

void TrayIcon::ShowBalloon(const std::string& title, const std::string& text) {
    if (!created_) return;
    nid_.uFlags = NIF_INFO;
    wcsncpy_s(nid_.szInfoTitle, Utf8ToWide(title).c_str(), _TRUNCATE);
    wcsncpy_s(nid_.szInfo, Utf8ToWide(text).c_str(), _TRUNCATE);
    nid_.dwInfoFlags = NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &nid_);
    nid_.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
}

void TrayIcon::SetCallbacks(std::function<void()> on_open_ui,
                            std::function<void()> on_reconnect,
                            std::function<void()> on_open_log,
                            std::function<void()> on_toggle_pause,
                            std::function<void()> on_quit) {
    on_open_ui_ = std::move(on_open_ui);
    on_reconnect_ = std::move(on_reconnect);
    on_open_log_ = std::move(on_open_log);
    on_toggle_pause_ = std::move(on_toggle_pause);
    on_quit_ = std::move(on_quit);
}

void TrayIcon::OnTrayMessage(LPARAM lparam) {
    switch (LOWORD(lparam)) {
        case WM_LBUTTONDBLCLK:
        case WM_LBUTTONUP:
            if (on_open_ui_) on_open_ui_();
            break;
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU:
            ShowContextMenu();
            break;
    }
}

void TrayIcon::ShowContextMenu() {
    HMENU menu = CreatePopupMenu();

    // 状态行：中文状态标签 + 调度器消息，与设置界面 v2 的六态语义一致。
    // 去掉 tooltip 里冗余的应用名前缀，并截断长文案避免菜单撑出屏幕。
    const std::wstring detail = StripTooltipPrefix(last_tooltip_);
    std::wstring status = std::wstring(L"状态：") + TrayStateLabel(state_);
    if (!detail.empty()) status += L" · " + detail;
    if (paused_) status += L"（已暂停自动重连）";
    if (status.size() > 60) status = status.substr(0, 57) + L"…";
    AppendMenuW(menu, MF_STRING | MF_GRAYED, kMenuStatus, status.c_str());

    // 版本行：短哈希来自 CMake 构建戳，排障时能直接对照跑的是哪次产物
    const std::wstring version = L"版本 " + Utf8ToWide(VersionString()) +
                                 L" · git " + Utf8ToWide(BuildCommitString());
    AppendMenuW(menu, MF_STRING | MF_GRAYED, kMenuVersion, version.c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING, kMenuOpenUi, L"打开设置…");
    AppendMenuW(menu, MF_STRING, kMenuReconnect, L"立即重连");
    AppendMenuW(menu, MF_STRING, kMenuTogglePause,
                paused_ ? L"恢复自动重连" : L"暂停自动重连");
    AppendMenuW(menu, MF_STRING, kMenuOpenLog, L"打开日志目录");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuQuit, L"退出");

    SetForegroundWindow(hwnd_);
    POINT pt;
    GetCursorPos(&pt);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
    // 标准收尾（MSDN KB135788）：确保菜单在点击别处时可靠消失
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

bool RunDaemonLoop(HINSTANCE hinst, AppConfig cfg, bool open_ui_on_start) {
    auto sch = std::make_shared<Scheduler>(cfg);
    TrayIcon tray;

    // 地址变更 / 睡眠唤醒时立即探测，是达成 15 秒恢复目标的关键
    NetworkChangeWatcher netwatch;
    netwatch.Start([sch]() { sch->NotifyNetworkChanged(); });

    // 调度线程（W2）：它是唯一跑 Tick 的线程，也就是唯一的状态写者。
    // 托盘主线程只刷新界面、只读快照；IPC 线程只发命令 —— 谁都不会再去摸
    // Scheduler 内部的字符串/计数（那正是旧实现的数据竞争来源）。
    sch->Start();

    // 恢复事件基线：启动后才发生的「稳定态非 Online → Online」才算恢复并弹通知。
    // 必须在启动任何可能耗时/阻塞的托盘/UI 流程之前取，别把这段期间的恢复漏成静默。
    unsigned long long seen_recovery = sch->Snapshot().recovery_generation;

    if (!tray.Create(hinst, "CampusNet-Keeper 启动中…")) {
        LogError("托盘图标创建失败");
        netwatch.Stop();
        return false;
    }
    LogInfo("进入托盘守护循环");

    // 精简版没有内嵌界面载荷：点「设置」/双击时不该拉起一个必弹错误框的子进程，
    // 改成气泡说明（用户看到的是"这个版本不含界面"，而不是一个莫名其妙的报错框）。
    std::string payload_err_storage;
    const EmbeddedPayload payload = LoadEmbeddedPayload(payload_err_storage);
    const bool has_ui_payload = payload.present;
    const std::string payload_err = payload_err_storage;

    auto open_ui = [&tray, has_ui_payload, payload_err]() {
        if (!has_ui_payload) {
            LogWarn("本版本不含内嵌设置界面（精简单文件版）：" + payload_err);
            tray.ShowBalloon("设置界面", "这是精简单文件版，不含设置界面。"
                                         "完整版请用 build.ps1 -SingleExe 构建。");
            return;
        }
        // 任务 26：真的启动设置界面（自身副本 + --ui）。
        // 已经在运行时只提示、不再开第二个窗口（托盘单击/双击都会走到这里）。
        if (UiProcessRunning()) {
            LogInfo("设置界面已在运行，忽略本次打开请求");
            tray.ShowBalloon("设置界面", "设置界面已在运行。");
            return;
        }
        if (LaunchUiProcess()) {
            LogInfo("已启动设置界面进程（--ui）");
        } else {
            LogError("启动设置界面进程失败");
            tray.ShowBalloon("设置界面", "无法启动设置界面，详见日志目录中的 keeper.log。");
        }
    };

    tray.SetCallbacks(
        open_ui,
        [sch, &tray]() {
            sch->ForceReconnect();
            tray.ShowBalloon("CampusNet-Keeper", "已触发立即重连");
        },
        [&tray]() {
            // 与设置界面「打开日志目录」统一到 logs 子目录（原来开的是应用数据根目录）
            std::string dir = AppDataSubDir("logs");
            OpenPathInExplorer(dir);
        },
        [sch, &tray]() {
            const bool paused = !sch->IsPaused();
            sch->SetPaused(paused);
            tray.SetPaused(paused);
            LogInfo(paused ? "用户已暂停自动重连（探测继续，不自动登录）"
                           : "用户已恢复自动重连");
            tray.ShowBalloon("自动重连", paused
                ? "已暂停：仍显示网络状态，但不会自动发起登录"
                : "已恢复：断线时会自动重新登录");
        },
        [&tray]() {
            LogInfo("用户通过托盘菜单「退出」");
            tray.SetQuitReason("托盘菜单「退出」");
            tray.Destroy();
            PostQuitMessage(0);
        });

    if (!SetTimer(tray.Hwnd(), kTimerId, kTimerIntervalMs, nullptr)) {
        LogError("定时器创建失败，守护循环无法刷新界面");
        sch->Stop();
        netwatch.Stop();
        tray.Destroy();
        return false;
    }

    // ---- 设置界面的 IPC（任务 25）----
    // 起命名管道服务并把命令交给 DaemonCommands；管道不可用时只记日志、不影响守护主功能。
    // 生命周期由局部变量管理：本函数返回时 ~PipeServer 会 Stop()（有界、不阻塞退出）。
    PipeServer ipc;
    {
        std::string ipc_err;
        if (ipc.Start([sch](const IpcRequest& req) { return HandleDaemonCommand(req, *sch); },
                      ipc_err)) {
            LogInfo("设置界面 IPC 已就绪：" + ipc.Name());
        } else {
            LogWarn("设置界面 IPC 启动失败：" + ipc_err + "（界面将连不上，守护功能不受影响）");
        }
    }

    // 用户**双击 exe**（无参数）首次启动时，托盘就绪后自动打开设置界面。
    // 否则双击后只有托盘图标（还可能被折叠进溢出区）——对用户来说就像"什么都没发生"。
    // 开机自启带 --autostart，不会走到这里。
    if (open_ui_on_start) {
        LogInfo("启动意图=双击/父进程交代：自动打开设置界面");
        open_ui();
    }

    RunState last_state = RunState::Disconnected;
    bool has_last = false;          // 首次状态更新（含 tooltip 初始化）必发生
    // 恢复通知只在调度器**确认的稳定态恢复**（recovery_generation 递增）时弹。
    // 不再靠托盘轮询 state 推边沿：探测会短暂经过 Probing/Authenticating，
    // 500ms 抽样一旦撞上就会把例行探测误报成「网络已恢复」（2026-12-21 实测连环误报）。

    MSG msg;
    for (;;) {
        // 抽出所有排队消息
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                KillTimer(tray.Hwnd(), kTimerId);
                // 先停调度线程：它可能正卡在一次慢探测里，等它把这轮跑完再拆别的，
                // 避免在别的线程还在用 Scheduler 时销毁托盘/IPC。
                sch->Stop();
                netwatch.Stop();
                tray.Destroy();
                // 落后一行也不留空白：来源为空说明退出路径没被识别到，
                // 这本身就是需要修的信号（"守护进程为什么没了"全靠这一行回答）
                const std::string why =
                    tray.QuitReason().empty() ? std::string("未记录（退出路径未识别）")
                                              : tray.QuitReason();
                LogInfo("守护循环退出，来源=" + why);
                cnk::RecordExit(why);
                return true;
            }
            if (msg.message == WM_TIMER && msg.wParam == kTimerId) {
                // 定时器只负责"该刷新界面了"：探测/登录由调度线程跑（W2）。
                // 旧实现在这里同步 Tick —— 一次慢探测（DNS 挂了、门户不回）就把
                // 托盘菜单和窗口消息卡住几秒，点「退出」都没反应。
                continue;
            }
            tray.SetPaused(sch->IsPaused());
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        const SchedulerSnapshot snap = sch->Snapshot();
        const RunState st = snap.state;
        if (!has_last || st != last_state) {
            std::string tip = "CampusNet-Keeper — " + snap.message;
            tray.SetState(st, tip);
            if (st == RunState::AuthFailed || st == RunState::NotCampusNetwork) {
                tray.ShowBalloon("需要处理", snap.message);
            }
            last_state = st;
            has_last = true;
        }
        // 恢复事件：调度器只在「曾经 Online，真实离开 Online 稳定态（离线/门户拦截/
        // 认证失败等）后重新确认 Online」时递增；例行探测中短暂的 Probing/Authenticating
        // 不递增。通知开关取快照里的当前生效值（配置热重载立即生效）。
        if (snap.recovery_generation != seen_recovery) {
            seen_recovery = snap.recovery_generation;
            // 日志（连接恢复）由调度器在产生事件的同一处写；托盘只负责弹气泡。
            if (snap.notify_on_reconnect)
                tray.ShowBalloon("网络已恢复", "网络连接已恢复正常");
        }

        // 空闲等待：有消息（含定时器到期）立刻醒，否则最多等 250ms。
        // 状态变化只由 WM_TIMER→Tick 产生，等待会被其唤醒，无需高频空转。
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 250, QS_ALLINPUT);
    }
}

const wchar_t* TrayStateLabel(RunState s) {
    switch (s) {
        case RunState::Online:           return L"在线";
        case RunState::Probing:          return L"探测中";
        case RunState::PortalDetected:   return L"需要认证";
        case RunState::Authenticating:   return L"认证中";
        case RunState::AuthFailed:       return L"认证失败";
        case RunState::NotCampusNetwork: return L"非校园网";
        case RunState::Disconnected:
        default:                         return L"未连接";
    }
}

}  // namespace cnk
