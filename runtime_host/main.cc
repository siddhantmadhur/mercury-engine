// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>

#include "debugger/crash_reporter.h"
#include "debugger/debugger.h"
#include "debugger/sentry_reporting.h"
#include "introspection/introspection.h"
#include "ipc_transport.h"
#include "version.h"
#include "worker_session.h"

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace {

using Mercury::runtime_host::IpcClient;
using Mercury::runtime_host::IpcFrame;
using Mercury::runtime_host::RecvStatus;
using Mercury::runtime_host::WorkerSession;

void PrintUsage(const char* argv0) {
  std::cerr << "Usage:\n"
            << "  " << argv0 << " --dump-engine-schema\n"
            << "  " << argv0
            << " --ipc-endpoint <socket_or_pipe> [--mach-service <name>]\n";
}

}  // namespace

int main(int argc, char** argv) {
  bool dump_schema = false;
  std::string ipc_endpoint;
  std::string mach_service;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--dump-engine-schema") {
      dump_schema = true;
    } else if (arg == "--ipc-endpoint" && i + 1 < argc) {
      ipc_endpoint = argv[++i];
    } else if (arg == "--mach-service" && i + 1 < argc) {
      mach_service = argv[++i];
    } else if (arg == "--help" || arg == "-h") {
      PrintUsage(argv[0]);
      return 0;
    } else {
      std::cerr << "mercury_runtime_host: unknown argument: " << arg << "\n";
      PrintUsage(argv[0]);
      return 2;
    }
  }

  if (dump_schema) {
    // Headless fast path: zero bgfx/GPU init, exits in <20ms.
    std::cout << Mercury::introspection::EngineSchemaJson() << "\n";
    std::cout.flush();
    return 0;
  }

  if (ipc_endpoint.empty()) {
    std::cerr << "mercury_runtime_host: missing --ipc-endpoint\n";
    PrintUsage(argv[0]);
    return 2;
  }

#if !defined(_WIN32)
  std::signal(SIGPIPE, SIG_IGN);
#endif

  Mercury::CrashReporter::Install("mercury_runtime_host",
                                  MERCURY_VERSION_STRING);

  Mercury::Sentry::ScopedSession sentry_guard;
  if (!Mercury::Sentry::IsDisabledByEnv()) {
    bool crash_reports = false;
    if (const char* raw = std::getenv("MERCURY_RUNTIME_HOST_CRASH_REPORTS")) {
      const std::string val(raw);
      crash_reports =
          (val == "1" || val == "true" || val == "yes" || val == "on");
    }
    Mercury::Sentry::Config sentry_cfg;
    sentry_cfg.dsn = std::string(Mercury::Sentry::kEditorDefaultDsn);
    sentry_cfg.release =
        std::string("mercury-editor@") + MERCURY_VERSION_STRING;
    sentry_cfg.environment =
        Mercury::Sentry::ResolveEnvironment({}, MERCURY_VERSION_STRING);
    sentry_cfg.app_name = "mercury_runtime_host";
    sentry_cfg.component = "runtime_host";
    if (const char* uid = std::getenv("MERCURY_RUNTIME_HOST_USER_ID")) {
      if (*uid) sentry_cfg.user_id = uid;
    }
    sentry_cfg.database_path =
        Mercury::CrashReporter::CrashDirectory().parent_path() / "sentry" /
        "runtime_host";
    // Only enable crash_reports in runtime_host (never session_health) so the
    // editor's release-health sessions are not double-counted.
    sentry_cfg.preferences.crash_reports = crash_reports;
    Mercury::Sentry::Init(sentry_cfg);
  }

  // Forward scrubbed warn/error engine diagnostics to opt-in Sentry Logs
  // (strictly gated inside CaptureLog on crash_reports consent + env opt-outs).
  PDebug::SetSink([](PDebug::Level level, const std::string& message) {
    if (level == PDebug::Level::kWarn) {
      Mercury::Sentry::CaptureLog(Mercury::Sentry::LogLevel::kWarn,
                                  "runtime_host", message);
    } else if (level == PDebug::Level::kError) {
      Mercury::Sentry::CaptureLog(Mercury::Sentry::LogLevel::kError,
                                  "runtime_host", message);
    }
  });
  struct PDebugSinkGuard {
    ~PDebugSinkGuard() { PDebug::SetSink(nullptr); }
  } pdebug_sink_guard;

  IpcClient client;
  std::string error;
  if (!client.Connect(ipc_endpoint, error)) {
    const std::string msg =
        "mercury_runtime_host: failed to connect to IPC endpoint '" +
        ipc_endpoint + "': " + error;
    Mercury::Sentry::CaptureLog(Mercury::Sentry::LogLevel::kError,
                                "runtime_host.ipc", msg);
    std::cerr << msg << "\n";
    return 1;
  }

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  Mercury::runtime_host::MachPortSender mach_sender;
  std::string mach_err;
  mach_sender.Connect(mach_service, mach_err);
#endif

  WorkerSession session(
      [&client](const nlohmann::json& message, int attach_fd,
                std::string& send_err) {
        return client.Send(message, attach_fd, send_err);
      }
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
      ,
      &mach_sender
#endif
  );

  while (true) {
    IpcFrame frame;
    const RecvStatus status = client.Recv(frame, error);
    if (status == RecvStatus::kEof) {
      return 0;
    }
    if (status == RecvStatus::kError) {
      const std::string msg = "mercury_runtime_host: IPC recv error: " + error;
      Mercury::Sentry::CaptureLog(Mercury::Sentry::LogLevel::kError,
                                  "runtime_host.ipc", msg);
      std::cerr << msg << "\n";
      return 1;
    }
#if !defined(_WIN32)
    if (frame.attached_fd >= 0) {
      close(frame.attached_fd);
      frame.attached_fd = -1;
    }
#endif

    bool should_exit = false;
    if (!session.HandleRequest(frame.payload, should_exit, error)) {
      const std::string msg = "mercury_runtime_host: send error: " + error;
      Mercury::Sentry::CaptureLog(Mercury::Sentry::LogLevel::kError,
                                  "runtime_host.ipc", msg);
      std::cerr << msg << "\n";
      return 1;
    }
    if (should_exit) {
      client.Close();
      return 0;
    }
  }

  return 0;
}
