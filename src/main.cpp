// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include <CLI/CLI.hpp>
#include <SDL3/SDL_messagebox.h>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include "common/arch.h"
#include "common/key_manager.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "core/debugger.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/file_sys/fs.h"
#include "core/ipc/ipc.h"
#include "core/loader/elf.h"
#include "core/user_manager.h"
#include "core/user_settings.h"
#include "emulator.h"
#include "imgui/big_picture/big_picture.h"
#include "input/controller.h"

#ifdef ENABLE_BACHATA_RUNTIME
#include "platform/bachata/runtime_client.h"
#endif

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#if defined(__linux__) && defined(ENABLE_BACHATA_RUNTIME)
#include <cstdio>
#include <cstring>
#include <signal.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#ifndef SYS_SECCOMP
#define SYS_SECCOMP 1
#endif
#if defined(__aarch64__)
#ifndef SYS_faccessat
#define SYS_faccessat 48
#endif
#ifndef SYS_faccessat2
#define SYS_faccessat2 439
#endif
#endif
#ifdef SHADPS4_ENABLE_FEX_GUEST_CPU
#include "core/fex/fex_guest_engine.h"
#endif

static struct sigaction g_old_sigsys_action;
static std::array<unsigned char, 65536> g_sigsys_altstack alignas(16) {};

#if defined(__aarch64__)
// Android app seccomp traps faccessat2 (exit 159). Replay as faccessat when no FEX guest thread
// owns the SIGSYS.
static bool BachataEmulateSeccompFaccessat2(siginfo_t* info, ucontext_t* ctx) {
    if (info == nullptr || ctx == nullptr) {
        return false;
    }
    if (info->si_code != SYS_SECCOMP || info->si_syscall != SYS_faccessat2) {
        return false;
    }
    register long x8 asm("x8") = SYS_faccessat;
    register long x0 asm("x0") = static_cast<long>(ctx->uc_mcontext.regs[0]);
    register long x1 asm("x1") = static_cast<long>(ctx->uc_mcontext.regs[1]);
    register long x2 asm("x2") = static_cast<long>(ctx->uc_mcontext.regs[2]);
    asm volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory", "cc");
    ctx->uc_mcontext.regs[0] = static_cast<uint64_t>(x0);
    ctx->uc_mcontext.pc += 4;
    return true;
}
#endif

static void BachataSigsysHandler(int signo, siginfo_t* info, void* uctx) {
    auto* ctx = reinterpret_cast<ucontext_t*>(uctx);
    uint64_t guest_rip = 0;
    uint64_t guest_syscall = 0;
    bool have_guest = false;
#ifdef SHADPS4_ENABLE_FEX_GUEST_CPU
    have_guest = Core::Fex::BachataQueryGuestRipSyscall(&guest_rip, &guest_syscall);
#endif
#if defined(__aarch64__)
    if (!have_guest && BachataEmulateSeccompFaccessat2(info, ctx)) {
        return;
    }
#endif
    char buf[512];
    const int len = snprintf(
        buf, sizeof(buf),
        "[Aegis.FEX.SIGSYS] signo=%d code=%d syscall=%d guest_rip=0x%lx guest_syscall=%lu pid=%d\n",
        info ? info->si_signo : signo, info ? info->si_code : 0, info ? info->si_syscall : -1,
        static_cast<unsigned long>(guest_rip), static_cast<unsigned long>(guest_syscall),
        ::getpid());
    if (len > 0) {
        (void)::write(STDERR_FILENO, buf, static_cast<size_t>(len));
    }
    ::sigaction(SIGSYS, &g_old_sigsys_action, nullptr);
    ::raise(SIGSYS);
}

static void InstallBachataSigsysHandler() {
    stack_t ss{};
    ss.ss_sp = g_sigsys_altstack.data();
    ss.ss_size = g_sigsys_altstack.size();
    ss.ss_flags = 0;
    (void)::sigaltstack(&ss, nullptr);

    struct sigaction sa{};
    sa.sa_sigaction = &BachataSigsysHandler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    (void)::sigaction(SIGSYS, &sa, &g_old_sigsys_action);
}
#endif

int main(int argc, char* argv[]) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif
#if defined(__linux__) && defined(ENABLE_BACHATA_RUNTIME)
    InstallBachataSigsysHandler();
#endif

#if defined(__APPLE__) && defined(ARCH_X86_64)
    int sysctl_ret = 0;
    size_t sysctl_size = sizeof(sysctl_ret);
    sysctlbyname("sysctl.proc_translated", &sysctl_ret, &sysctl_size, nullptr, 0);
    if (sysctl_ret != 1) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "shadPS4",
                                 "shadPS4 only supports Apple Silicon Macs.", nullptr);
        std::cout << "shadPS4 only supports Apple Silicon Macs." << std::endl;
        return -1;
    }
#endif

    CLI::App app{"shadPS4 Emulator CLI"};

    // ---- CLI state ----
    std::optional<std::string> gamePath;
    std::vector<std::string> gameArgs;
    std::optional<std::filesystem::path> overrideRoot;
#ifdef ENABLE_BACHATA_RUNTIME
    std::optional<std::filesystem::path> bachataSocket;
    std::optional<std::filesystem::path> bachataStorageRoot;
    std::optional<std::filesystem::path> patchSessionPath;
#endif
    std::optional<int> waitPid;
    bool waitForDebugger = false;
    bool userfaultfd = false;

    std::optional<std::string> fullscreenStr;
    bool ignoreGamePatch = false;
    bool showFps = false;
    bool configClean = false;
    bool configGlobal = false;
    bool bigPicture = false;
    bool sameProcess = false;
    bool append_log{};

    std::optional<std::filesystem::path> addGameFolder;
    std::optional<std::filesystem::path> setAddonFolder;
    std::optional<std::string> patchFile;

    std::vector<std::pair<std::filesystem::path, std::string>> mounts;
    static std::vector<std::string> env_vars;

    // ---- Options ----
    app.add_option("guest_arg", gamePath, "Game path or ID");
    app.add_option("-g,--game", gamePath, "Game path or ID");
    app.add_option("-p,--patch", patchFile, "Patch file to apply");
    app.add_flag("-i,--ignore-game-patch", ignoreGamePatch,
                 "Disable automatic loading of game patches");

    app.add_flag("-b,--big-picture", bigPicture, "Start in Big Picture Mode");
    app.add_flag("--same-process", sameProcess,
                 "Launch the game in the same process when using Big Picture Mode");

    app.add_option("-f,--fullscreen", fullscreenStr, "Fullscreen mode (true|false)");

    app.add_option("--override-root", overrideRoot)->check(CLI::ExistingDirectory);
#ifdef ENABLE_BACHATA_RUNTIME
    app.add_option("--bachata-socket", bachataSocket, "Android runtime control socket");
    app.add_option("--bachata-storage-root", bachataStorageRoot,
                   "Android app-private storage root")
        ->check(CLI::ExistingDirectory);
    app.add_option("--patch-session", patchSessionPath,
                   "Managed patch launch session file (frozen snapshot staged by Android)");
#endif

    app.add_flag("--wait-for-debugger", waitForDebugger);
    app.add_option("--wait-for-pid", waitPid);
#ifdef __linux__
    app.add_flag("--userfaultfd", userfaultfd,
                 "Enable userfaultfd for tracking memory (Linux only)");
#endif

    app.add_flag("--show-fps", showFps);
    app.add_flag("--config-clean", configClean);
    app.add_flag("--config-global", configGlobal);
    app.add_flag("--log-append", append_log);

    app.add_option("--add-game-folder", addGameFolder)->check(CLI::ExistingDirectory);
    app.add_option("--set-addon-folder", setAddonFolder)->check(CLI::ExistingDirectory);
    app.add_option("--mount", mounts, "Mount source to destination");
    app.add_option("-e,--env", env_vars, "Environment variables to pass to the guest");

    app.allow_extras();

    if (argc == 1) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "shadPS4",
                                 "This is a CLI application. Please use the '-b' flag for Big "
                                 "Picture mode, or QTLauncher for a standalone GUI:\n"
                                 "https://github.com/shadps4-emu/shadps4-qtlauncher/releases",
                                 nullptr);
        std::cout << app.help();
        return -1;
    }

    try {
        bool double_dash_found = false;
        int double_dash_index = argc;
        for (int i = 0; i < argc; i++) {
            if (double_dash_found) {
                gameArgs.emplace_back(argv[i]);
            }
            if (!double_dash_found && std::string(argv[i]) == "--") {
                double_dash_found = true;
                double_dash_index = i;
            }
        }
        if (double_dash_found) {
            app.parse(double_dash_index, argv);
        } else {
            app.parse(argc, argv);
        }
    } catch (const CLI::ParseError& e) {
        return app.exit(e);
    }

#ifdef ENABLE_BACHATA_RUNTIME
    auto runtime_client = Platform::Bachata::RuntimeClient::Disabled();
    if (bachataSocket.has_value()) {
        if (!bachataStorageRoot.has_value() ||
            !Platform::Bachata::ValidateSocketPath(*bachataSocket, *bachataStorageRoot)) {
            std::cerr << "--bachata-socket must be absolute and inside --bachata-storage-root\n";
            return 1;
        }
        auto connected = Platform::Bachata::RuntimeClient::Connect(*bachataSocket);
        if (!connected.has_value() || !connected->SendHello()) {
            std::cerr << "Failed to connect runtime socket\n";
            return 1;
        }
        runtime_client = std::move(*connected);
        if (!runtime_client.SendStarting()) {
            std::cerr << "Failed to send Starting event\n";
            return 1;
        }
    }
    if (bachataStorageRoot.has_value()) {
        MemoryPatcher::g_managed_storage_root = *bachataStorageRoot;
    }
    if (patchSessionPath.has_value()) {
        if (!bachataStorageRoot.has_value() ||
            !Platform::Bachata::ValidateSocketPath(*patchSessionPath, *bachataStorageRoot)) {
            std::cerr << "--patch-session must be absolute and inside --bachata-storage-root\n";
            return 1;
        }
        MemoryPatcher::g_managed_session_path = *patchSessionPath;
    }
    if (gamePath.has_value() && std::filesystem::path(*gamePath).is_absolute()) {
        const std::filesystem::path early_eboot_path(*gamePath);
        Core::Loader::Elf executable;
        executable.Open(early_eboot_path);
        if (!std::filesystem::exists(early_eboot_path) || !executable.IsElfFile()) {
            std::cerr << "Invalid PS4 executable: " << early_eboot_path << '\n';
            runtime_client.SendError("CONTENT_INVALID");
            runtime_client.SendStopped(1);
            return 1;
        }
    }
#endif

    if (waitPid)
        Core::Debugger::WaitForPid(*waitPid);

    Common::Log::Setup("shadps4.log");
    LOG_INFO(Debug, "Run: {}", fmt::join(std::span(argv, argc), " "));

    IPC::Instance().Init();
    KeyManager::GetInstance()->LoadFromFile();
    EmulatorSettings.Load();
    UserSettings.Load();

#ifdef ENABLE_BACHATA_RUNTIME
    UserManagement.LoginUser(UserManagement.GetUserByPlayerIndex(1), 1);
    if (auto* user = UserManagement.GetUserByPlayerIndex(1)) {
        auto* controllers = Common::Singleton<Input::GameControllers>::Instance();
        (*controllers)[0]->user_id = user->user_id;
        (*controllers)[0]->ConnectController(nullptr);
    }
#endif

    if (bigPicture) {
        BigPictureMode::Launch(argv[0], sameProcess);
        return 0;
    }

    if (addGameFolder) {
        EmulatorSettings.AddGameInstallDir(*addGameFolder);
        EmulatorSettings.Save();
        LOG_INFO(Config, "Game folder successfully saved.");
        return 0;
    }

    if (setAddonFolder) {
        EmulatorSettings.SetAddonInstallDir(*setAddonFolder);
        EmulatorSettings.Save();
        LOG_INFO(Config, "Addon folder successfully saved.");
        return 0;
    }

    if (!gamePath.has_value()) {
        if (!gameArgs.empty()) {
            gamePath = gameArgs.front();
            gameArgs.erase(gameArgs.begin());
        } else {
            LOG_ERROR(Debug, "Please provide a game path or ID.");
#ifdef ENABLE_BACHATA_RUNTIME
            runtime_client.SendError("CONTENT_INVALID");
            runtime_client.SendStopped(1);
#endif
            return 1;
        }
    }

    if (patchFile)
        MemoryPatcher::patch_file = *patchFile;
    if (ignoreGamePatch)
        Core::FileSys::MntPoints::ignore_game_patches = true;

    if (fullscreenStr) {
        if (*fullscreenStr == "true") {
            EmulatorSettings.SetFullScreen(true);
        } else if (*fullscreenStr == "false") {
            EmulatorSettings.SetFullScreen(false);
        } else {
            LOG_ERROR(Debug, "Invalid argument for --fullscreen (use true|false)");
            return 1;
        }
    }

    if (showFps)
        EmulatorSettings.SetShowFpsCounter(true);
    if (configClean)
        EmulatorSettings.SetConfigMode(ConfigMode::Clean);
    if (configGlobal)
        EmulatorSettings.SetConfigMode(ConfigMode::Global);
    if (userfaultfd)
        EmulatorSettings.SetUserfaultfdTracking(true);

    std::filesystem::path ebootPath(*gamePath);
    const auto archive_component_exists = [](const std::filesystem::path& p) -> bool {
        std::filesystem::path accum;
        for (const auto& comp : p) {
            accum /= comp;
            if (comp.extension() == ".zar") {
                return std::filesystem::is_regular_file(accum);
            }
        }
        return false;
    };
    if (!std::filesystem::exists(ebootPath) && !archive_component_exists(ebootPath)) {
        bool found = false;
        for (const auto& installDir : EmulatorSettings.GetGameInstallDirs()) {
            if (auto foundPath = Common::FS::FindGameByID(installDir, *gamePath, 0)) {
                ebootPath = *foundPath;
                found = true;
                break;
            }
        }
        if (!found) {
            for (const auto& installDir : EmulatorSettings.GetGameInstallDirs()) {
                if (auto foundPath = Common::FS::FindGameByID(installDir, *gamePath, 5)) {
                    ebootPath = *foundPath;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            LOG_ERROR(Debug, "Game ID or file path not found: {}", *gamePath);
#ifdef ENABLE_BACHATA_RUNTIME
            runtime_client.SendError("CONTENT_INVALID");
            runtime_client.SendStopped(1);
#endif
            return 1;
        }
    }

    auto* emulator = Common::Singleton<Core::Emulator>::Instance();
    emulator->executableName = argv[0];
    emulator->waitForDebuggerBeforeRun = waitForDebugger;
#ifdef ENABLE_BACHATA_RUNTIME
    if (runtime_client.IsEnabled() &&
        !runtime_client.StartInputReader([](const Platform::Bachata::ControllerSnapshot& snapshot) {
            auto* controllers = Common::Singleton<Input::GameControllers>::Instance();
            const std::array<int, 6> axes = {
                snapshot.left_x,       snapshot.left_y, snapshot.right_x,
                snapshot.right_y,      snapshot.left_trigger, snapshot.right_trigger,
            };
            auto* controller = (*controllers)[snapshot.slot];
            controller->ApplyRemoteState(
                static_cast<Libraries::Pad::OrbisPadButtonDataOffset>(snapshot.buttons), axes,
                snapshot.touch_down, snapshot.touch_x / 1920.0f, snapshot.touch_y / 1080.0f);
            if (snapshot.has_motion) {
                controller->UpdateGyro(snapshot.gyro);
                controller->UpdateAcceleration(snapshot.accel);
                controller->PollState();
            }
        })) {
        std::cerr << "Failed to start runtime input reader\n";
        runtime_client.SendError("INPUT_UNAVAILABLE");
        runtime_client.SendStopped(1);
        return 1;
    }
    emulator->onRuntimeRunning = [&runtime_client]() { runtime_client.SendRunning(); };
    Platform::Bachata::SetActiveRuntimeClient(&runtime_client);
    emulator->onRuntimeError = [&runtime_client](std::string_view code) {
        runtime_client.SendError(code);
    };
    emulator->onRuntimeStopped = [&runtime_client](int exit_code) {
        runtime_client.SendStopped(exit_code);
    };
#endif
    emulator->Run(ebootPath, gameArgs, overrideRoot, mounts, env_vars, append_log);

    return 0;
}
