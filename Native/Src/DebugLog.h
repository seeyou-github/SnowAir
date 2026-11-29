#pragma once
// 临时调试日志（录屏「鼠标穿透」排查专用，定位完把本文件与全部 dbglog::line 调用一起删掉）
//
// 用法：从 cmd / PowerShell 里启动 ScreenShut.exe，日志直接打在同一个控制台；
// 同时追加写 %TEMP%\ScreenShut-debug.log，没挂上控制台（双击启动）时也能复盘。
// 全部日志以 "[PIERCE]" 开头，便于 grep。
#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <string>

namespace dbglog
{
	// GUI 子系统程序默认没有控制台：挂到启动它的那个控制台上，再拿 CONOUT$ 写。
	inline HANDLE consoleOut()
	{
		static HANDLE h = []() -> HANDLE {
			if (!AttachConsole(ATTACH_PARENT_PROCESS)) return nullptr;
			return CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE | FILE_SHARE_READ,
				nullptr, OPEN_EXISTING, 0, nullptr);
		}();
		return h;
	}

	inline FILE* logFile()
	{
		static FILE* f = []() -> FILE* {
			wchar_t dir[MAX_PATH]{};
			if (!GetTempPathW(MAX_PATH, dir)) return nullptr;
			std::wstring path = std::wstring(dir) + L"ScreenShut-debug.log";
			FILE* fp = nullptr;
			_wfopen_s(&fp, path.c_str(), L"a");
			return fp;
		}();
		return f;
	}

	inline void line(const char* fmt, ...)
	{
		char buf[1024]{};
		SYSTEMTIME st{};
		GetLocalTime(&st);
		int n = snprintf(buf, sizeof(buf), "%02u:%02u:%02u.%03u ",
			(unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond, (unsigned)st.wMilliseconds);
		if (n < 0) n = 0;
		if (n > (int)sizeof(buf) - 4) n = (int)sizeof(buf) - 4;
		va_list ap;
		va_start(ap, fmt);
		const int m = vsnprintf(buf + n, sizeof(buf) - (size_t)n - 2, fmt, ap);
		va_end(ap);
		if (m > 0) {
			const int left = (int)sizeof(buf) - n - 2;
			n += (m < left) ? m : left;
		}
		buf[n++] = '\n';
		buf[n] = 0;
		if (HANDLE h = consoleOut()) {
			DWORD wrote = 0;
			WriteFile(h, buf, (DWORD)n, &wrote, nullptr);
		}
		if (FILE* f = logFile()) {
			fputs(buf, f);
			fflush(f);
		}
		OutputDebugStringA(buf);
	}
}
