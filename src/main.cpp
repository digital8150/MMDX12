#include <Windows.h>
#include <shellapi.h>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <string>

#include <dbghelp.h>

#include "app/App.h"
#include "core/Log.h"

#pragma comment(lib, "shell32.lib")

namespace {

void LogStack(CONTEXT ctx);

// Symbolized crash report, written through the app logger (mmdx12.log is flushed by every line).
LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
    const DWORD64 addr = (DWORD64)ep->ExceptionRecord->ExceptionAddress;
    LOG_ERROR("CRASH 0x%08lX at 0x%llX", (unsigned long)ep->ExceptionRecord->ExceptionCode,
              (unsigned long long)addr);
    LogStack(*ep->ContextRecord);
    return EXCEPTION_EXECUTE_HANDLER;
}

// abort() / std::terminate / CRT invalid parameter end in a fail-fast that skips the filter above: log the stack of
// the thread that aborts first (an exception escaping a worker thread or a parallel algorithm lands here).
void LogStackHere(const char* why) {
    LOG_ERROR("CRASH %s", why);
    CONTEXT ctx{};
    RtlCaptureContext(&ctx);
    LogStack(ctx);
}

void OnAbortSignal(int) { LogStackHere("abort"); }
[[noreturn]] void OnTerminate() {
    LogStackHere("std::terminate");
    std::_Exit(3);
}
void OnInvalidParameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
    LogStackHere("CRT invalid parameter");
    std::_Exit(3);
}

void LogStack(CONTEXT ctx) {
    HANDLE proc = GetCurrentProcess();
    SymInitialize(proc, nullptr, TRUE);
    STACKFRAME64 sf{};
    sf.AddrPC.Offset = ctx.Rip;
    sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = ctx.Rbp;
    sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Offset = ctx.Rsp;
    sf.AddrStack.Mode = AddrModeFlat;

    for (int i = 0; i < 32 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, GetCurrentThread(), &sf, &ctx, nullptr,
                                          SymFunctionTableAccess64, SymGetModuleBase64, nullptr);
         ++i) {
        char buf[sizeof(SYMBOL_INFO) + 256];
        auto* si = (SYMBOL_INFO*)buf;
        si->SizeOfStruct = sizeof(SYMBOL_INFO);
        si->MaxNameLen = 255;
        DWORD64 disp = 0;
        IMAGEHLP_LINE64 line{sizeof(line)};
        DWORD ld = 0;
        const char* name = SymFromAddr(proc, sf.AddrPC.Offset, &disp, si) ? si->Name : "?";

        char module[MAX_PATH] = "?";
        IMAGEHLP_MODULE64 mi{sizeof(mi)};
        if (SymGetModuleInfo64(proc, sf.AddrPC.Offset, &mi) && mi.ModuleName[0]) {
            lstrcpynA(module, mi.ModuleName, sizeof(module));
        }

        if (SymGetLineFromAddr64(proc, sf.AddrPC.Offset, &ld, &line))
            LOG_ERROR("  #%d %s!%s %s:%lu", i, module, name, line.FileName, line.LineNumber);
        else
            LOG_ERROR("  #%d %s!%s", i, module, name);
    }

    mmdx::LogCloseFile();
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* f;
        freopen_s(&f, "CONOUT$", "w", stdout);
        freopen_s(&f, "CONOUT$", "w", stderr);
    }
    SetUnhandledExceptionFilter(CrashFilter);
    std::signal(SIGABRT, OnAbortSignal);
    std::set_terminate(OnTerminate);
    _set_invalid_parameter_handler(OnInvalidParameter);
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i)
        if (std::wstring(argv[i]) == L"--team-segment") mmdx::LogSetFileName(L"mmdx12.segment.log");
    mmdx::AppOptions opt = mmdx::ParseCommandLine(argc, argv);
    LocalFree(argv);
    mmdx::App app;
    return app.Run(inst, opt);
}
