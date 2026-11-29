#include "pch.h"
#include <dwmapi.h>
#include <atomic>
#include <chrono>
#include <thread>
#include "App.h"
#include "Setting.h"
#include "Tray.h"
#include "TrayIcon.h"
#include "Lang.h"
#include "Util.h"
#include "./Win/WinCap.h"
#include "./Win/WinPin.h"
#include "./Win/WinSetting.h"
#include "./Win/WinQuickTranslate.h"
#include "./Win/ScreenCapture.h"
#include "Ocr/LwPpOcrEngine.h"
#include "SingleInstance.h"

std::unique_ptr<App> app;

namespace {
    // —— 贴图全部关掉后的空闲资源回收 ——
    constexpr int kIdleReleaseDelayMs = 1200;
    UINT_PTR g_idleReleaseTimer{ 0 };
    // —— OCR 引擎空闲回收 ——
    // 引擎常驻几十到几百 MB，但冷启动要重新加载模型（明显卡顿）。最后一次使用/关闭后
    // 空闲满 5 分钟才还回去；期间再用一次就重新计时。
    constexpr UINT kOcrIdleReleaseMs{ 5 * 60 * 1000 };
    UINT_PTR g_ocrIdleTimer{ 0 };
    std::atomic<ULONGLONG> g_lastOcrUseMs{ 0 };

    void armOcrIdleTimer(UINT ms);

    void releaseOcrIfIdle()
    {
        const ULONGLONG last = g_lastOcrUseMs.load(std::memory_order_relaxed);
        const ULONGLONG now = GetTickCount64();
        const ULONGLONG idle = now > last ? now - last : 0;
        // 还没满 5 分钟：按剩余时间再排一次（last == 0 表示从没用过，引擎没加载，直接收）
        if (last && idle < (ULONGLONG)kOcrIdleReleaseMs) {
            armOcrIdleTimer((UINT)(kOcrIdleReleaseMs - idle));
            return;
        }
        // 正在识别：拿不到锁就过几秒再试，绝不让 UI 线程等识别跑完
        if (!LwPpOcrEngine::releaseIfIdle()) {
            armOcrIdleTimer(5000);
            return;
        }
        armOcrIdleTimer(kOcrIdleReleaseMs);
    }

    void armOcrIdleTimer(UINT ms)
    {
        if (g_ocrIdleTimer) KillTimer(nullptr, g_ocrIdleTimer);
        // hWnd 传 NULL 的线程定时器会忽略 nIDEvent 另发一个 id，必须记住返回值才能 Kill
        g_ocrIdleTimer = SetTimer(nullptr, 0, ms, +[](HWND, UINT, UINT_PTR id, DWORD) {
            KillTimer(nullptr, id);
            if (g_ocrIdleTimer != id) return;
            g_ocrIdleTimer = 0;
            releaseOcrIfIdle();
        });
    }

    void releaseIdleGraphicsNow()
    {
        // 期间又贴上了新的贴图：这次不收了
        if (WinPin::hasWindow()) return;
        // 还有别的 Ling 窗口（截图 / 设置 / 工具条 / 菜单）开着：图形设备不能拆
        auto* lingApp = Ling::App::get();
        if (!lingApp || !lingApp->windows.empty()) return;
        // 标注复制缓冲里的形状可能还挂着设备资源，拆设备前先清掉
        AnnotHost::clearShapeClipboard();
        // 图形设备（D3D/D2D + 它内部的显存 / 内存分配池）：一个窗口都没有了就没有用处
        Ling::D2D::dispose();
        // 已释放的页还给系统，任务管理器里能直接看到内存回落
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    }
}

void App::scheduleIdleRelease()
{
    auto* lingApp = Ling::App::get();
    if (!lingApp) return;
    // 延迟一拍再收：关掉一张又马上贴下一张时不会反复重建 D3D 设备。
    // 调用方本来就在 UI 线程（WinPin 的关闭回调在 dq 里），直接用 UI 定时器，
    // 不再为每次关贴图 detach 一个工作线程。
    if (g_idleReleaseTimer) KillTimer(nullptr, g_idleReleaseTimer);
    g_idleReleaseTimer = SetTimer(nullptr, 0, kIdleReleaseDelayMs, +[](HWND, UINT, UINT_PTR id, DWORD) {
        KillTimer(nullptr, id);
        if (g_idleReleaseTimer != id) return;   // 期间又安排过一次：这次作废
        g_idleReleaseTimer = 0;
        releaseIdleGraphicsNow();
    });
}

void App::noteOcrActivity()
{
    g_lastOcrUseMs.store(GetTickCount64(), std::memory_order_relaxed);
}

namespace {
    // 前台窗口是否占满整个显示器：其他程序的无边框全屏 / 独占全屏都算。
    // 本进程自己的窗口（截图、演示画布、贴图等全屏）不算，避免自己全屏时把热键关掉。
    bool foregroundFullscreen()
    {
        HWND fg = GetForegroundWindow();
        if (!fg || !IsWindowVisible(fg) || IsIconic(fg)) return false;
        DWORD pid{ 0 };
        GetWindowThreadProcessId(fg, &pid);
        if (pid == GetCurrentProcessId()) return false;
        wchar_t cls[64]{};
        GetClassNameW(fg, cls, _countof(cls));
        // 桌面 / 任务栏这类壳窗口本身就是"满屏"的，不算全屏应用
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0
            || wcscmp(cls, L"Shell_TrayWnd") == 0) return false;
        // 带标题栏的最大化窗口不算全屏：任务栏设成自动隐藏时，最大化的窗口矩形同样铺满显示器，
        // 只看矩形会误判 —— 用户只是最大化浏览网页就把全局热键全关了。真全屏窗口不处于
        // 「带标题栏 + 最大化」状态（游戏常见的无边框窗口模式即使被最大化也照样算全屏）。
        if (IsZoomed(fg) && (GetWindowLongW(fg, GWL_STYLE) & WS_CAPTION)) return false;
        RECT rc{};
        if (!GetWindowRect(fg, &rc)) return false;
        MONITORINFO mi{ sizeof(MONITORINFO) };
        if (!GetMonitorInfoW(MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST), &mi)) return false;
        const RECT& m = mi.rcMonitor;
        // 留 1px 容差：部分全屏窗口带不可见的 1px 边框
        return rc.left <= m.left + 1 && rc.top <= m.top + 1
            && rc.right >= m.right - 1 && rc.bottom >= m.bottom - 1;
    }

    // —— 前台窗口全屏检测（事件驱动） ——
    // 以前是 1 秒轮询一次，绝大多数时候什么都没变。改成 WinEvent 钩子：只在真的换了
    // 前台窗口、或前台窗口的位置/大小变化时判断一次，并用一个短定时器合并突发事件。
    constexpr UINT kFullscreenProbeDelayMs{ 150 };
    HWINEVENTHOOK g_foregroundHook{ nullptr };
    HWINEVENTHOOK g_locationHook{ nullptr };
    UINT_PTR g_fullscreenProbeTimer{ 0 };

    void scheduleFullscreenProbe();

    void CALLBACK onForegroundWinEvent(HWINEVENTHOOK, DWORD event, HWND hwnd,
        LONG idObject, LONG idChild, DWORD, DWORD)
    {
        if (event == EVENT_SYSTEM_FOREGROUND) {
            scheduleFullscreenProbe();
            return;
        }
        // 位置/大小变化只关心前台窗口本身：拖窗口、最大化、进出全屏都会走到这里
        if (event == EVENT_OBJECT_LOCATIONCHANGE && idObject == OBJID_WINDOW && idChild == 0
            && hwnd && hwnd == GetForegroundWindow()) {
            scheduleFullscreenProbe();
        }
    }

    void scheduleFullscreenProbe()
    {
        // 合并突发事件：切全屏/拖动窗口会在极短时间内连发一串事件
        if (g_fullscreenProbeTimer) KillTimer(nullptr, g_fullscreenProbeTimer);
        g_fullscreenProbeTimer = SetTimer(nullptr, 0, kFullscreenProbeDelayMs,
            +[](HWND, UINT, UINT_PTR id, DWORD) {
                KillTimer(nullptr, id);
                if (g_fullscreenProbeTimer != id) return;
                g_fullscreenProbeTimer = 0;
                auto* st = Setting::get();
                if (!st) return;
                st->setHotkeysSuppressed(st->getPauseHotkeysFullscreen() && foregroundFullscreen());
                // 前台切换也是把「被别的程序占着的热键」抢回来的时机（见 Setting::retryHotkeys）
                st->retryHotkeys();
            });
    }
}


void App::init()
{
    auto ptr = new App();
    app.reset(ptr);
    // 启动阶段只挂托盘待命：托盘图标走 Ling::D2D::getNoDevice()，只建 D2D 工厂与字体，不建 D3D 设备。
    // 但启动流程里若有人真的用到了图形设备，那一刻还没有任何窗口，用完也就没人回收 —— 于是"什么都没操作"
    // 也要常驻二十几 MB，一直到第一次截图/设置窗口关闭（窗口数归零）才降下来。这里等启动流程走完补一刀：
    // 仍然没有窗口就把设备放掉，下次真正要画时 D2D::get() 会自动重建。
    SetTimer(nullptr, 0, 1500, +[](HWND, UINT, UINT_PTR id, DWORD) {
        KillTimer(nullptr, id);
        auto* lapp = Ling::App::get();
        if (lapp && lapp->windows.empty())
            Ling::D2D::dispose();
    });
    // 首次截图慢的大头是 Tip/comctl32 首次初始化（约 150ms）。启动 2s 后（1.5s 的 D2D dispose
    // 之后）用一个隐藏小窗 + Tip 预热一次，代价约 0.2MB；首次截图从 ~256ms 降到 ~101ms。
    // SCREENSHUT_WARMUP=off 可关闭；=tipd2d 可切到极速档（常驻 D2D 设备，~15.8MB，~48ms）。
    SetTimer(nullptr, 0x5A1A, 2000, +[](HWND, UINT, UINT_PTR id, DWORD) {
        KillTimer(nullptr, id);
        auto* lapp = Ling::App::get();
        if (lapp && lapp->windows.empty())
            WinCap::warmupOnce();
    });
    // 全屏窗口监听：设置里开了「全屏窗口时关闭全局热键」后，其他程序全屏时暂停全部热键，
    // 退出全屏自动恢复。用 WinEvent 钩子代替 1 秒轮询：只有前台切换 / 窗口位置变化时才判断，
    // 回调在 UI 线程执行（WINEVENT_OUTOFCONTEXT 通过本线程消息队列派发）。
    g_foregroundHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
        nullptr, onForegroundWinEvent, 0, 0, WINEVENT_OUTOFCONTEXT);
    g_locationHook = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE,
        nullptr, onForegroundWinEvent, 0, 0, WINEVENT_OUTOFCONTEXT);
    // OCR 引擎的空闲回收：常驻但只在最后一次使用/关闭满 5 分钟后才释放，
    // 避免每次开关截图/贴图都冷启动一次（加载模型要几百毫秒）。
    armOcrIdleTimer(kOcrIdleReleaseMs);
    // 启动时补一次全屏判断：若程序是在全屏应用之上启动的，没有前台切换事件也要先把热键摘掉
    scheduleFullscreenProbe();
}

void App::dispose()
{
    // 事件钩子和空闲定时器都挂在 UI 线程的消息队列上，先摘掉再拆窗口
    if (g_foregroundHook) { UnhookWinEvent(g_foregroundHook); g_foregroundHook = nullptr; }
    if (g_locationHook) { UnhookWinEvent(g_locationHook); g_locationHook = nullptr; }
    if (g_fullscreenProbeTimer) { KillTimer(nullptr, g_fullscreenProbeTimer); g_fullscreenProbeTimer = 0; }
    if (g_idleReleaseTimer) { KillTimer(nullptr, g_idleReleaseTimer); g_idleReleaseTimer = 0; }
    if (g_ocrIdleTimer) { KillTimer(nullptr, g_ocrIdleTimer); g_ocrIdleTimer = 0; }
    LwPpOcrEngine::release();
    // 托盘单例的析构还会去碰 Ling 的事件表、菜单窗口和图标缓存，必须赶在它们之前拆；
    // 留到静态析构时，图标缓存（TrayIcon 里的 g_cache）可能已被先一步销毁 → 退出时崩溃
    Tray::dispose();
    // 窗口对象是文件级静态变量，交给静态析构就晚了（那时 CoUninitialize 已经跑完），
    // 所以趁这里把还开着的窗口先放掉
    WinPin::dispose();
    WinCap::dispose();
    WinQuickTranslate::dispose();
    WinSetting::dispose();
    // 标注复制缓冲里的形状可能还挂着设备资源，Ling::dispose 拆设备前先清掉
    AnnotHost::clearShapeClipboard();
    Lang::dispose();
    Setting::dispose();
    app.reset();
}

App* App::get()
{
    return app.get();
}

void App::createBitmapFromBGRA(int w, int h, const std::vector<BYTE>& data, ID2D1Bitmap1** img)
{
    if (!img || w <= 0 || h <= 0) return;
    if (data.size() < (size_t)w * 4 * h) return;
    D2D1_BITMAP_PROPERTIES1 props = {
       .pixelFormat{D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)},
       .dpiX{96.0f}, .dpiY{96.0f}, .bitmapOptions{D2D1_BITMAP_OPTIONS_NONE}
    };
    auto d2d = Ling::D2D::get();
    d2d->deviceContext->CreateBitmap(D2D1::SizeU(w, h), data.data(), w * 4, props, img);
}

void App::takeScreenShot(int x, int y, int w, int h, ID2D1Bitmap1** img)
{
    // GDI 抓屏（BitBlt+GetDIBits）与建位图分开：前者可放工作线程（见 WinCap::init），
    // 这里保留同步实现供兜底路径使用。截图走 ScreenCapture（HDR 屏优先生效），失败回退 GDI。
    auto data = ScreenCapture::captureOrGdi(x, y, w, h);
    createBitmapFromBGRA(w, h, data, img);
}

std::tuple<int, int, int, int> App::getScreenArea()
{
	return std::make_tuple(GetSystemMetrics(SM_XVIRTUALSCREEN), 
        GetSystemMetrics(SM_YVIRTUALSCREEN), 
        GetSystemMetrics(SM_CXVIRTUALSCREEN), 
        GetSystemMetrics(SM_CYVIRTUALSCREEN));
}

bool App::supportsCaptureExclusion()
{
    // 老系统上这个调用不但不失败，还会把窗口变成捕获画面里的一整块黑（实测 build 18363：
    // 返回 TRUE，读回来的 affinity 就是 0x11 —— 内核照存，可那会儿的 DWM 只认"非零即
    // 受保护内容"，一律涂黑）。所以必须自己拦住，让老系统退回"照旧被录进去"。
    // GetVersionEx 会被兼容性清单骗，只有 RtlGetVersion 给的是真版本号
    static const bool supported = []() {
        OSVERSIONINFOW vi{ sizeof(vi) };
        auto rtlGetVersion = (LONG(WINAPI*)(OSVERSIONINFOW*))GetProcAddress(
            GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
        return rtlGetVersion && rtlGetVersion(&vi) == 0 && vi.dwBuildNumber >= 19041;
    }();
    return supported;
}

void App::excludeFromCapture(HWND hwnd)
{
    if (!hwnd || !supportsCaptureExclusion()) return;
    SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
}

void App::clearCaptureExclusion(HWND hwnd)
{
	if (!hwnd) return;
	SetWindowDisplayAffinity(hwnd, WDA_NONE);
}

// 托盘「截取全屏」：静默模式下直接抓图；关闭「静默截图」时带整屏选区进入工具栏，由用户手动完成。
void App::captureFullScreenSilent()
{
	auto [sx, sy, sw, sh] = getScreenArea();
	if (sw <= 0 || sh <= 0) return;
	// 「静默截图」关闭：跳过框选直接带选区进标注，显示工具栏，由用户手动完成
	if (!Setting::get()->getSilentCapture()) {
		WinCap::beginWithRect(RECT{ sx, sy, sx + sw, sy + sh });
		return;
	}
	auto pixels = ScreenCapture::captureOrGdi(sx, sy, sw, sh);
	if (pixels.empty()) return;

	// 文件名与「功能设置 → 文件输出 → 手动保存文件名格式」同一套模板（默认 ScreenShut_{{YYYY-MM-DD_HH-mm-ss}}），
	// 落到默认输出目录（桌面）；扩展名与编码取「保存格式」（PNG/JPEG/WebP/BMP）。
	// 「仅复制图片」档不落盘
	auto* st = Setting::get();
	const int action = st->getCaptureFinishAction();
	const std::wstring ext = Util::extensionFromSaveFormat(st->getSaveFormat());
	const std::wstring path = (action != 3) ? Util::buildSavePath(
		st->getManualSaveFormat(), Setting::defaultManualSaveFormat(), ext) : std::wstring{};
	const bool saved = !path.empty() && Util::saveToFile(path, sw, sh, pixels.data());

	if (action == 1 && saved) Util::addFileToClipboard(path);
	else if (action == 2 && saved) Util::addFileToClipboardCut(path);
	else Util::saveToClipboard(sw, sh, pixels.data());
	// 静默截图没有窗口可反馈：托盘图标临时换成绿色的「成功」勾，1.2s 后自动恢复
	TrayIcon::flashSuccess();
}

// 全局热键「截取焦点窗口」：静默模式直接抓当前前台窗口；关闭「静默截图」时改为带窗口选区进入工具栏。
// 与 captureFullScreenSilent 的差别只在"抓哪块"；文件名统一走「手动保存文件名格式」，
// 其中 {{FOCUS_WINDOW_APP_NAME}} 会替换成前台应用名。
void App::captureFocusedWindowSilent()
{
	HWND fg = GetForegroundWindow();
	if (!fg) return;
	DWORD pid = 0;
	GetWindowThreadProcessId(fg, &pid);
	if (!pid) return;
	// 自己的窗口里只认「真正的窗口」：设置页；
	// 截图遮罩、托盘菜单、工具条这些不截（截出来是废图）
	const bool ownWindow = (pid == GetCurrentProcessId());
	if (ownWindow) {
		bool allowed = false;
		if (auto* lapp = Ling::App::get()) {
			for (auto* w : lapp->windows) {
				if (!w || w->hwnd != fg) continue;
				allowed = dynamic_cast<WinSetting*>(w) != nullptr;
				break;
			}
		}
		if (!allowed) return;
	}

	// 扩展边框（DWM）比 GetWindowRect 更贴近用户看到的那一圈；取不到再退回 GetWindowRect
	RECT rc{};
	if (FAILED(DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
		if (!GetWindowRect(fg, &rc)) return;
	}
	const int w = rc.right - rc.left;
	const int h = rc.bottom - rc.top;
	if (w <= 0 || h <= 0) return;
	// 「静默截图」关闭：跳过框选，直接把前台窗口区域带进标注工具栏
	if (!Setting::get()->getSilentCapture()) {
		WinCap::beginWithRect(rc);
		return;
	}

	// 应用名要在覆盖/任何窗口出现前取（此刻前台仍是目标窗口）
	std::wstring appName = Util::foregroundAppName();
	// 截自己的窗口时 foregroundAppName 会返回空（同进程不取名字），文件名占位符补一个
	if (appName.empty() && ownWindow) appName = L"ScreenShut";
	auto pixels = ScreenCapture::captureOrGdi(rc.left, rc.top, w, h);
	if (pixels.empty()) return;

	const std::wstring ext = Util::extensionFromSaveFormat(Setting::get()->getSaveFormat());
	// 文件名走「手动保存文件名格式」（已并入原焦点窗口格式），仍支持 {{FOCUS_WINDOW_APP_NAME}}
	// 「仅复制图片」档不落盘
	const bool saveFile = Setting::get()->getCaptureFinishAction() != 3;
	const std::wstring path = saveFile ? Util::buildSavePath(
		Setting::get()->getManualSaveFormat(), Setting::defaultManualSaveFormat(), ext, appName) : std::wstring{};
	const bool saved = !path.empty() && Util::saveToFile(path, w, h, pixels.data());

	if (Setting::get()->getCaptureFinishAction() == 1 && saved) Util::addFileToClipboard(path);
	else if (Setting::get()->getCaptureFinishAction() == 2 && saved) Util::addFileToClipboardCut(path);
	else Util::saveToClipboard(w, h, pixels.data());
	// 静默截图没有窗口可反馈：托盘图标临时换成绿色的「成功」勾，1.2s 后自动恢复
	TrayIcon::flashSuccess();
}

App::App()
{
    Ling::init();
    auto app = Ling::App::get();
    app->initArgs();
    Ling::D2D::addFonts({ L"icon.ttf" });
    // 录制中直接退出会让编码线程和 D3D 设备一起卡住，退出前先把录制停掉
    app->onBeforeQuit.add([]() { WinCap::stopIfRecording(); });

    // 提权重启时需等待上一实例退出，该步骤必须在单实例判定之前
    if (auto it = app->args.find(L"--wait-pid"); it != app->args.end()) {
        DWORD pid = static_cast<DWORD>(std::stoul(it->second));
        if (HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
            WaitForSingleObject(h, 15000);
            CloseHandle(h);
        }
    }

    // 单实例判定在读取配置之前进行：第二个实例仅通知已有实例打开设置中心，
    // 不读写 config.json，避免多余的同步盘写入，以及仅应由主实例执行的迁移。
    bool hotkeysYielded = false;
    const auto autoQuitIt = app->args.find(L"--auto-quit");
    const bool autoQuit = autoQuitIt != app->args.end() && autoQuitIt->second == L"true";
    if (!autoQuit) {
        // 单实例 + 全局热键归属：完整版与 Lite 版可以并存，但热键只归完整版
        const auto decision = enforceSingleInstance();
        if (!decision.continueLaunch) {
            // 已经由同类实例接管：本进程必须真的退出（仅从 init 返回的话
            // wWinMain 会继续跑消息循环，进程会挂着不走）
            if (auto* lingApp = Ling::App::get()) lingApp->exit(0);
            return;
        }
        hotkeysYielded = !decision.ownHotkeys;
    }

    Setting::init();
    // 上面判定出的热键归属要等配置就绪再应用（applyHotkeys 会据此决定注册与否）
    if (hotkeysYielded && Setting::get()) Setting::get()->setHotkeysYielded(true);
    Lang::init();

    // 每次启动按当前配置同步一次开机自启登记：开启时把 Run 值指向当前 exe，
    // 关闭时清掉残留的值和键（换目录 / 升级后也能自动接管）。
    Setting::get()->syncAutoStart();

    if (autoQuit) {
        WinCap::init();
    }
    else {
        Tray::init();
        // 打开软件不再"随即进入截图模式"：一律先只挂托盘图标待命。
        // 截图的触发交给：托盘图标单击（按设置 → 截图 / 打开设置 / 无操作，见 Tray.cpp）、
        // 全局热键，或再次运行 exe（等同"打开设置"）。
        // 只有显式命令行入口 --enter=pin/long/video/ocr/demo/edit 才直接进入对应模式
        // （--enter=demo 由 WinCap::init() 换成演示画布，不需要框选）；
        // --enter=tray 同样是纯托盘待命（开机自启走无参数的 exe 路径，行为一致）。
        const auto enterIt = app->args.find(L"--enter");
        const bool enterDirect = enterIt != app->args.end()
            && enterIt->second != L"tray" && enterIt->second != L"true";
        if (enterDirect) {
            WinCap::init();
            return;
        }
    }
}