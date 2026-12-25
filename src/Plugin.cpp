#include "PCH.h"
#include "FirstPersonShield.h"
#include "ShieldBlock.h"
#include "ShieldExclusion.h"
#include "ShieldFit.h"
#include "ShieldModels.h"

#ifdef DEBUG_LOGGING
#include <Windows.h>
#include <DbgHelp.h>
#endif

namespace
{
    void InitializeLogger()
    {
        if (auto path = SKSE::log::log_directory())
        {
            *path /= "GuardianShieldNoHand.log";
            auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
            auto logger = std::make_shared<spdlog::logger>("global", sink);
            spdlog::set_default_logger(logger);
            spdlog::set_level(spdlog::level::info);
            spdlog::flush_on(spdlog::level::info);
            spdlog::info("Logger iniciado.");
        }
    }

    void GlobalMessageHandler(SKSE::MessagingInterface::Message *msg)
    {
        if (!msg)
            return;
        if (msg->type == SKSE::MessagingInterface::kDataLoaded)
        {
            ShieldExclusion::Install();
            ShieldBlock::Install();
            FirstPersonShield::Install();
            ShieldModels::Install();
            ShieldFit::Install();
        }
        else if (msg->type == SKSE::MessagingInterface::kPreLoadGame)
        {
            ShieldFit::ReleaseReferences();
        }
    }

    bool LoadPlugin(const SKSE::LoadInterface *skse)
    {
        SKSE::Init(skse, {.trampoline = true, .trampolineSize = 128});
        InitializeLogger();
        DEBUG_LOG("[Startup] RegisterListener");
        if (const auto mi = SKSE::GetMessagingInterface())
        {
            mi->RegisterListener(GlobalMessageHandler);
        }
        DEBUG_LOG("[Startup] SKSEPluginLoad done");
        return true;
    }

#ifdef DEBUG_LOGGING
    constexpr DWORD kCppExceptionCode = 0xE06D7363;
    constexpr int kMaxFaultFrames = 24;
    bool g_loadFaultReported = false;

    const char *FaultName(DWORD code)
    {
        switch (code)
        {
        case EXCEPTION_ACCESS_VIOLATION:
            return "access violation";
        case EXCEPTION_BREAKPOINT:
            return "breakpoint";
        case EXCEPTION_STACK_OVERFLOW:
            return "stack overflow";
        case kCppExceptionCode:
            return "C++ exception";
        case EXCEPTION_ILLEGAL_INSTRUCTION:
            return "illegal instruction";
        default:
            return "other";
        }
    }

    const char *BaseName(const char *path)
    {
        const char *slash = std::strrchr(path, '\\');
        const char *fwd = std::strrchr(path, '/');
        if (fwd && (!slash || fwd > slash))
            slash = fwd;
        return slash ? slash + 1 : path;
    }

    std::string DescribeModule(DWORD64 addr)
    {
        HMODULE mod = nullptr;
        constexpr DWORD kFlags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
        if (!GetModuleHandleExW(kFlags, reinterpret_cast<LPCWSTR>(addr), &mod) || !mod)
        {
            return std::format("0x{:016X}", addr);
        }
        char path[MAX_PATH]{};
        const char *name = GetModuleFileNameA(mod, path, MAX_PATH) != 0 ? BaseName(path) : "unknown";
        return std::format("{}+0x{:X}", name, addr - reinterpret_cast<DWORD64>(mod));
    }

    std::string DescribeAddress(DWORD64 addr)
    {
        std::string out = DescribeModule(addr);
        alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + MAX_SYM_NAME]{};
        auto *symbol = reinterpret_cast<SYMBOL_INFO *>(buffer);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = MAX_SYM_NAME;
        DWORD64 displacement = 0;
        if (SymFromAddr(GetCurrentProcess(), addr, &displacement, symbol))
        {
            out += std::format(" {}+0x{:X}", symbol->Name, displacement);
            IMAGEHLP_LINE64 line{};
            line.SizeOfStruct = sizeof(line);
            DWORD lineDisplacement = 0;
            if (SymGetLineFromAddr64(GetCurrentProcess(), addr, &lineDisplacement, &line) && line.FileName)
            {
                out += std::format(" ({}:{})", BaseName(line.FileName), line.LineNumber);
            }
        }
        return out;
    }

    std::string PluginFolder()
    {
        HMODULE self = nullptr;
        constexpr DWORD kFlags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
        char path[MAX_PATH]{};
        if (!GetModuleHandleExW(kFlags, reinterpret_cast<LPCWSTR>(&PluginFolder), &self) ||
            GetModuleFileNameA(self, path, MAX_PATH) == 0)
        {
            return {};
        }
        std::string folder{path};
        folder.resize(static_cast<std::size_t>(BaseName(path) - path));
        return folder;
    }

    LONG ReportLoadFault(EXCEPTION_POINTERS *ep)
    {
        if (g_loadFaultReported || !ep || !ep->ExceptionRecord || !ep->ContextRecord)
        {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        g_loadFaultReported = true;
        const auto *record = ep->ExceptionRecord;
        const DWORD code = record->ExceptionCode;
        const auto faultAddr = reinterpret_cast<DWORD64>(record->ExceptionAddress);
        DEBUG_LOG("[Startup] load fault: code=0x{:08X} ({}) at {}", code, FaultName(code),
                        DescribeModule(faultAddr));
        if (code == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2)
        {
            const ULONG_PTR kind = record->ExceptionInformation[0];
            const char *access = kind == 0 ? "read" : kind == 1 ? "write"
                                                  : kind == 8   ? "execute"
                                                                : "unknown";
            DEBUG_LOG("[Startup] load fault: access violation, {} at 0x{:016X}", access,
                            static_cast<DWORD64>(record->ExceptionInformation[1]));
        }

        if (code == EXCEPTION_STACK_OVERFLOW)
            return EXCEPTION_CONTINUE_SEARCH;

        const HANDLE process = GetCurrentProcess();
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        const std::string searchPath = PluginFolder();
        const bool ownSymbols =
            SymInitialize(process, searchPath.empty() ? nullptr : searchPath.c_str(), TRUE) != FALSE;
        if (!ownSymbols)
        {
            DEBUG_LOG("[Startup] load fault: SymInitialize failed (error {}), frames may lack symbols",
                            GetLastError());
        }

        CONTEXT context = *ep->ContextRecord;
        STACKFRAME64 frame{};
        frame.AddrPC.Offset = context.Rip;
        frame.AddrPC.Mode = AddrModeFlat;
        frame.AddrStack.Offset = context.Rsp;
        frame.AddrStack.Mode = AddrModeFlat;
        frame.AddrFrame.Offset = context.Rbp;
        frame.AddrFrame.Mode = AddrModeFlat;
        for (int i = 0; i < kMaxFaultFrames; ++i)
        {
            if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, GetCurrentThread(), &frame, &context, nullptr,
                             SymFunctionTableAccess64, SymGetModuleBase64, nullptr) ||
                frame.AddrPC.Offset == 0)
            {
                break;
            }
            DEBUG_LOG("[Startup] load fault: frame {}: {}", i, DescribeAddress(frame.AddrPC.Offset));
        }
        if (ownSymbols)
            SymCleanup(process);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    bool LoadPluginWithFaultReport(const SKSE::LoadInterface *skse)
    {
        __try
        {
            return LoadPlugin(skse);
        }
        __except (ReportLoadFault(GetExceptionInformation()))
        {
            return false;
        }
    }
#endif
}

SKSE_PLUGIN_LOAD(const SKSE::LoadInterface *skse)
{
#ifdef DEBUG_LOGGING
    return LoadPluginWithFaultReport(skse);
#else
    return LoadPlugin(skse);
#endif
}