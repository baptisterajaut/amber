/***

    Olive - Non-Linear Video Editor
    Copyright (C) 2019  Olive Team

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.

***/

#include <QApplication>
#include <QThread>
#include <QWindow>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <rhi/qrhi.h>

#if QT_CONFIG(vulkan)
#include <QVulkanInstance>
#endif
#if QT_CONFIG(vulkan) && defined(VK_VERSION_1_0)
#define AMBER_HAS_VULKAN 1
#endif

#if defined(AMBER_HAS_VULKAN) && defined(AMBER_HAS_WAYLAND_CLIENT) && QT_CONFIG(wayland)
#define AMBER_CHECK_WAYLAND_DECORATIONS 1
#include <wayland-client.h>
#include <QGuiApplication>
#include <cstring>
#endif

#include "global/debug.h"
#include "global/config.h"
#include "global/global.h"
#include "panels/timeline.h"
#include "ui/mediaiconservice.h"
#include "ui/mainwindow.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavfilter/avfilter.h>
}

#if AMBER_HAS_VULKAN
static QVulkanInstance s_vulkanInstance;
#endif

#if defined(Q_OS_WIN) && defined(__MINGW32__)
// MinGW keeps thread_local in emutls, which frees a thread's storage from a winpthread key destructor, and
// libstdc++ runs C++ thread_local destructors from another key. winpthread calls key destructors in creation
// order, and the emutls key is normally created first, so Qt's per-thread cleanup (Qt 6.9+) reads its
// already-freed currentThreadData and faults at every thread exit (QTBUG-139361). The fault is swallowed, but
// winpthread's key lock stays read-held, so the next key create/delete, ExitProcess included, waits forever:
// the process outlives its window and cannot be killed. Creating libstdc++'s key first makes the C++
// destructors run while emutls storage is still alive. Priority 101 runs before every other static
// initializer of the executable; the DLLs it loads don't touch thread_local while initializing. The
// executable links the CRT's own __cxa_thread_atexit, so libstdc++'s (the one Qt uses) is looked up by name.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static void noop_thread_dtor(void*) {}
static int thread_atexit_anchor;
__attribute__((constructor(101))) static void create_thread_atexit_key_first() {
  using ThreadAtexit = int (*)(void (*)(void*), void*, void*);
  HMODULE libstdcxx = GetModuleHandleW(L"libstdc++-6.dll");
  auto thread_atexit =
      libstdcxx ? reinterpret_cast<ThreadAtexit>(GetProcAddress(libstdcxx, "__cxa_thread_atexit")) : nullptr;
  if (thread_atexit) thread_atexit(noop_thread_dtor, &thread_atexit_anchor, libstdcxx);
}

// The fix above depends on initialization order inside the toolchain's DLLs, so a Qt or MinGW update can undo
// it silently. One QThread is ended at startup under a vectored handler, which sees the fault even though the
// loader swallows it. If it faults, the process would hang in ExitProcess: it ends with TerminateProcess
// instead, once main() has returned, skipping only DLL detach (everything is saved in closeEvent by then).
static std::atomic<DWORD> probe_thread_id{0};
static std::atomic<bool> thread_exit_faulted{false};
static int exit_code = 0;
static LONG CALLBACK catch_thread_exit_fault(EXCEPTION_POINTERS* e) {
  if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && GetCurrentThreadId() == probe_thread_id)
    thread_exit_faulted = true;
  return EXCEPTION_CONTINUE_SEARCH;
}
static void exit_without_dll_detach() {
  fflush(nullptr);
  TerminateProcess(GetCurrentProcess(), exit_code);
}
static void check_thread_exit_cleanup() {
  PVOID handler = AddVectoredExceptionHandler(1, catch_thread_exit_fault);
  HANDLE probe_handle = nullptr;
  QThread* probe = QThread::create([&probe_handle] {
    probe_thread_id = GetCurrentThreadId();
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &probe_handle, SYNCHRONIZE, FALSE, 0);
  });
  probe->start();
  probe->wait();
  // QThread::wait() returns once run() is over, possibly before the OS thread runs its exit callbacks, where the
  // fault happens: the thread object itself is signaled only after them.
  if (probe_handle) {
    WaitForSingleObject(probe_handle, INFINITE);
    CloseHandle(probe_handle);
  }
  delete probe;
  RemoveVectoredExceptionHandler(handler);
  if (thread_exit_faulted) {
    qCritical() << "Qt thread cleanup faults at thread exit (QTBUG-139361 workaround not effective with this "
                   "toolchain); the process will skip DLL detach when it exits";
    std::atexit(exit_without_dll_detach);
  }
}
#endif

static RhiBackend parseRhiBackend(const char* name) {
  if (!strcmp(name, "vulkan")) return RhiBackend::Vulkan;
  if (!strcmp(name, "metal")) return RhiBackend::Metal;
  if (!strcmp(name, "d3d12")) return RhiBackend::D3D12;
  if (!strcmp(name, "d3d11")) return RhiBackend::D3D11;
  if (!strcmp(name, "opengl") || !strcmp(name, "gl")) return RhiBackend::OpenGL;
  printf("[WARNING] Unknown RHI backend '%s', using auto\n", name);
  return RhiBackend::Auto;
}

#if AMBER_CHECK_WAYLAND_DECORATIONS
// Qt draws no client-side decorations on a Vulkan window (qwaylandwindow.cpp: "client side decorations do not work
// with Vulkan backend"), and the viewer's QRhiWidget makes the main window one. So on a compositor that doesn't
// draw them either (no zxdg_decoration_manager_v1: GNOME, Cinnamon, Weston), the main window has no title bar (#85).
// Returns false only when connected to Wayland and the compositor lacks the protocol.
static bool wayland_compositor_draws_decorations() {
  auto* wl_app = qApp->nativeInterface<QNativeInterface::QWaylandApplication>();
  wl_display* display = wl_app ? wl_app->display() : nullptr;
  if (display == nullptr) return true;  // not on Wayland (X11, XWayland)

  // A private queue, so the roundtrip below dispatches only our registry events, not Qt's
  wl_event_queue* queue = wl_display_create_queue(display);
  auto* wrapper = static_cast<wl_display*>(wl_proxy_create_wrapper(display));
  wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapper), queue);
  wl_registry* registry = wl_display_get_registry(wrapper);

  bool found = false;
  static const wl_registry_listener listener = {
      [](void* data, wl_registry*, uint32_t, const char* interface, uint32_t) {
        if (std::strcmp(interface, "zxdg_decoration_manager_v1") == 0) *static_cast<bool*>(data) = true;
      },
      [](void*, wl_registry*, uint32_t) {},
  };
  wl_registry_add_listener(registry, &listener, &found);
  wl_display_roundtrip_queue(display, queue);

  wl_registry_destroy(registry);
  wl_proxy_wrapper_destroy(wrapper);
  wl_event_queue_destroy(queue);
  return found;
}
#endif

int main(int argc, char *argv[]) {
  amber::Global = std::unique_ptr<OliveGlobal>(new OliveGlobal);

  bool launch_fullscreen = false;
  QString load_proj;

  bool use_internal_logger = true;

  if (argc > 1) {
    for (int i=1;i<argc;i++) {
      if (argv[i][0] == '-') {
        if (!strcmp(argv[i], "--version") || !strcmp(argv[i], "-v")) {
#ifndef GITHASH
          qWarning() << "No Git commit information found";
#endif
          printf("%s\n", amber::AppName.toUtf8().constData());
          return 0;
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
          printf("Usage: %s [options] [filename]\n\n"
                 "[filename] is the file to open on startup.\n\n"
                 "Options:\n"
                 "\t-v, --version\t\tShow version information\n"
                 "\t-h, --help\t\tShow this help\n"
                 "\t-f, --fullscreen\tStart in full screen mode\n"
                 "\t--rhi-backend <name>\tSet RHI backend (vulkan, metal, d3d12, d3d11, opengl)\n"
                 "\t--disable-shaders\tDisable shaders (for debugging)\n"
                 "\t--no-debug\t\tDisable internal debug log and output directly to console\n"
                 "\t--disable-blend-modes\tDisable shader-based blending for older GPUs\n"
                 "\t--translation <file>\tSet an external language file to use\n"
                 "\n"
                 "Environment Variables:\n"
                 "\tAMBER_RHI_BACKEND\tSet RHI backend (vulkan, metal, d3d12, d3d11, opengl)\n"
                 "\tOLIVE_EFFECTS_PATH\tSpecify a path to search for GLSL shader effects\n"
                 "\tFREI0R_PATH\t\tSpecify a path to search for Frei0r effects\n"
                 "\tOLIVE_LANG_PATH\t\tSpecify a path to search for translation files\n"
                 "\n", argv[0]);
          return 0;
        } else if (!strcmp(argv[i], "--fullscreen") || !strcmp(argv[i], "-f")) {
          launch_fullscreen = true;
        } else if (!strcmp(argv[i], "--rhi-backend")) {
          if (i + 1 < argc) {
            amber::CurrentRuntimeConfig.rhi_backend = parseRhiBackend(argv[++i]);
          } else {
            printf("[ERROR] No backend name specified\n");
            return 1;
          }
        } else if (!strcmp(argv[i], "--disable-shaders")) {
          amber::CurrentRuntimeConfig.shaders_are_enabled = false;
        } else if (!strcmp(argv[i], "--no-debug")) {
          use_internal_logger = false;
        } else if (!strcmp(argv[i], "--disable-blend-modes")) {
          amber::CurrentRuntimeConfig.disable_blending = true;
        } else if (!strcmp(argv[i], "--translation")) {
          if (i + 1 < argc && argv[i + 1][0] != '-') {
            amber::CurrentRuntimeConfig.external_translation_file = argv[++i];
          } else {
            printf("[ERROR] No translation file specified\n");
            return 1;
          }
#if defined(Q_OS_WIN) && defined(__MINGW32__)
        } else if (!strcmp(argv[i], "--check-thread-exit")) {
          // CI smoke test of the Windows package (undocumented): exit code 1 if thread exit faults, and the
          // job's timeout catches a process that doesn't exit at all.
          check_thread_exit_cleanup();
          exit_code = thread_exit_faulted ? 1 : 0;
          fprintf(stderr, "thread-exit check: %s\n", thread_exit_faulted ? "FAULT (QTBUG-139361)" : "ok");
          std::exit(exit_code);
#endif
        } else {
          printf("[ERROR] Unknown argument '%s'\n", argv[i]);
          return 1;
        }
      } else if (load_proj.isEmpty()) {
        load_proj = argv[i];
      }
    }
  }

  // Env var override (CLI takes precedence)
  if (amber::CurrentRuntimeConfig.rhi_backend == RhiBackend::Auto) {
    QByteArray env = qgetenv("AMBER_RHI_BACKEND");
    if (!env.isEmpty()) {
      amber::CurrentRuntimeConfig.rhi_backend = parseRhiBackend(env.constData());
    }
  }

  if (use_internal_logger) {
    qInstallMessageHandler(debug_message_handler);
  }

  // Work around Qt 6.10 PipeWire backend bug: Bluetooth audio sinks are not
  // enumerated.  Force the PulseAudio backend which works correctly through
  // pipewire-pulse.  Safe on native PulseAudio systems and no-ops on Windows/macOS.
  qputenv("QT_AUDIO_BACKEND", "pulseaudio");

  // Work around missing window decorations on GNOME Wayland
  if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
    QByteArray session_type = qgetenv("XDG_SESSION_TYPE");
    QByteArray current_desktop = qgetenv("XDG_CURRENT_DESKTOP");
    if ((session_type == "wayland" || !qgetenv("WAYLAND_DISPLAY").isEmpty()) &&
        current_desktop.toLower().contains("gnome")) {
      qputenv("QT_QPA_PLATFORM", "xcb");
    }
  }

  // OpenGL fallback surface format (used when GL backend is selected)
  QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
  QSurfaceFormat format;
  format.setDepthBufferSize(24);
  format.setVersion(3, 2);
  format.setProfile(QSurfaceFormat::CompatibilityProfile);
  QSurfaceFormat::setDefaultFormat(format);

  QApplication a(argc, argv);
#if defined(Q_OS_WIN) && defined(__MINGW32__)
  check_thread_exit_cleanup();
#endif
  a.setWindowIcon(QIcon(":/icons/amber64.png"));

  // Create Vulkan instance (needed by both QRhiWidget and offscreen QRhi when using Vulkan)
#if AMBER_HAS_VULKAN
  {
    RhiBackend b = amber::CurrentRuntimeConfig.rhi_backend;
    bool want_vulkan = (b == RhiBackend::Auto || b == RhiBackend::Vulkan);
    if (want_vulkan) {
      // Without an explicit API version Qt passes apiVersion = 0 to vkCreateInstance, which
      // QRhi reads back as "Vulkan 1.0" and which then disables every 1.1+ code path it has.
      // It also makes the Vulkan loader shipped in Ubuntu 24.04 (1.3.275, fixed in 1.3.276)
      // print a bogus VUID-VkApplicationInfo-apiVersion error, which AppImage users report as
      // a crash (#75). Ask for 1.1 when the loader has it; older loaders report 1.0 and are
      // left on the untouched path.
      if (s_vulkanInstance.supportedApiVersion() >= QVersionNumber(1, 1)) {
        s_vulkanInstance.setApiVersion(QVersionNumber(1, 1));
      }
      s_vulkanInstance.setExtensions(QRhiVulkanInitParams::preferredInstanceExtensions());
      if (!s_vulkanInstance.create()) {
        qWarning() << "Failed to create QVulkanInstance, Vulkan backend unavailable";
      } else {
        amber::CurrentRuntimeConfig.vulkan_instance = &s_vulkanInstance;
      }
    }
  }
#endif

  // Probe: verify Vulkan QRhi actually works (instance can create without usable GPU)
#if AMBER_HAS_VULKAN
  if (amber::CurrentRuntimeConfig.vulkan_instance != nullptr) {
    QRhiVulkanInitParams probeParams;
    probeParams.inst = &s_vulkanInstance;
    std::unique_ptr<QRhi> probe(QRhi::create(QRhi::Vulkan, &probeParams));
    if (!probe) {
      qWarning() << "Vulkan instance created but no usable GPU found, disabling Vulkan";
      amber::CurrentRuntimeConfig.vulkan_instance = nullptr;
    } else if (probe->driverInfo().deviceType == QRhiDriverInfo::CpuDevice) {
      qWarning() << "Vulkan device is software-only ("
                 << probe->driverInfo().deviceName
                 << "), preferring OpenGL (Vulkan kept as last-resort fallback)";
      amber::CurrentRuntimeConfig.vulkan_is_software = true;
    }
  }
#endif

  // Validate explicit backend is available on this platform
  {
    RhiBackend b = amber::CurrentRuntimeConfig.rhi_backend;
    if (b == RhiBackend::Vulkan && amber::CurrentRuntimeConfig.vulkan_instance == nullptr) {
      qWarning() << "Vulkan requested but unavailable, falling back to OpenGL";
      amber::CurrentRuntimeConfig.rhi_backend = RhiBackend::OpenGL;
    }
#if !defined(Q_OS_MACOS) && !defined(Q_OS_IOS)
    if (b == RhiBackend::Metal) {
      qWarning() << "Metal backend only available on macOS/iOS, falling back to OpenGL";
      amber::CurrentRuntimeConfig.rhi_backend = RhiBackend::OpenGL;
    }
#endif
#if !defined(Q_OS_WIN)
    if (b == RhiBackend::D3D12 || b == RhiBackend::D3D11) {
      qWarning() << "D3D12/D3D11 backend only available on Windows, falling back to OpenGL";
      amber::CurrentRuntimeConfig.rhi_backend = RhiBackend::OpenGL;
    }
#endif
  }

#if AMBER_CHECK_WAYLAND_DECORATIONS
  if (amber::CurrentRuntimeConfig.rhi_backend == RhiBackend::Vulkan && !wayland_compositor_draws_decorations()) {
    qWarning() << "Vulkan backend chosen explicitly: this Wayland compositor doesn't draw window decorations and Qt "
                  "can't draw them on a Vulkan window, the main window will have no title bar";
  }
#endif

  // Resolve Auto to platform-specific default
  if (amber::CurrentRuntimeConfig.rhi_backend == RhiBackend::Auto) {
#if defined(Q_OS_MACOS) || defined(Q_OS_IOS)
    amber::CurrentRuntimeConfig.rhi_backend = RhiBackend::Metal;
#elif defined(Q_OS_WIN)
    amber::CurrentRuntimeConfig.rhi_backend = RhiBackend::D3D12;
#else
    amber::CurrentRuntimeConfig.rhi_backend =
        (amber::CurrentRuntimeConfig.vulkan_instance != nullptr && !amber::CurrentRuntimeConfig.vulkan_is_software)
            ? RhiBackend::Vulkan : RhiBackend::OpenGL;
#if AMBER_CHECK_WAYLAND_DECORATIONS
    if (amber::CurrentRuntimeConfig.rhi_backend == RhiBackend::Vulkan && !wayland_compositor_draws_decorations()) {
      qInfo() << "Wayland compositor without server-side decorations, preferring OpenGL so the main window keeps its "
                 "title bar";
      amber::CurrentRuntimeConfig.rhi_backend = RhiBackend::OpenGL;
    }
#endif
#endif
  }

  amber::media_icon_service = std::unique_ptr<MediaIconService>(new MediaIconService());

  QCoreApplication::setOrganizationName("ambervideoeditor.org");
  QCoreApplication::setOrganizationDomain("ambervideoeditor.org");
  QCoreApplication::setApplicationName("Amber");
  QGuiApplication::setDesktopFileName("org.ambervideoeditor.Amber");

  MainWindow w(nullptr);

  // Associate Vulkan instance with the main window (required for QRhiWidget Vulkan backend)
#if AMBER_HAS_VULKAN
  if (s_vulkanInstance.isValid()) {
    w.winId();  // force native window handle creation
    if (w.windowHandle()) {
      w.windowHandle()->setVulkanInstance(&s_vulkanInstance);
    }
  }
#endif

  QObject::connect(&w, &MainWindow::finished_first_paint, amber::Global.get(), &OliveGlobal::finished_initialize, Qt::QueuedConnection);

  if (!load_proj.isEmpty()) {
    amber::Global->load_project_on_launch(load_proj);
  }
  if (launch_fullscreen) {
    w.showFullScreen();
  } else {
    w.showMaximized();
  }

  int ret = a.exec();

  // Null the Vulkan instance so QWaylandVulkanWindow::invalidateSurface()
  // skips its vkDestroySurfaceKHR call, preventing a double-free.
#if AMBER_HAS_VULKAN
  if (w.windowHandle())
    w.windowHandle()->setVulkanInstance(nullptr);
#endif

#if defined(Q_OS_WIN) && defined(__MINGW32__)
  exit_code = ret;
#endif
  return ret;
}
