// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * rpc_host.h
 *
 * Hosts the local gRPC server inside the editor. RpcHost owns the Go gRPC
 * transport (cli/internal/rpcserver via libmercury_rpc.a) and the C++ tool
 * host that forwards every tool call onto the editor's UI thread, through the
 * tool registry, and back.
 *
 * Life cycle: EditorScene owns one RpcHost. ApplySettings() starts, stops, or
 * restarts the server so it matches the editor settings, and keeps the
 * per-process instance descriptor (<ConfigDir>/instances/<pid>.json) in step
 * so the `mercury` CLI can discover any running editor. Stop() runs on project
 * close and on editor exit.
 *
 * Threading: the gRPC transport calls the tool host on its Go worker
 * goroutines. The tool host only copies the arguments out and queues the work
 * for the UI thread (wxTheApp->CallAfter in the editor; tests can replace that
 * step with SetDispatcherForTest), guarded by an alive token. If the editor is
 * going away the reply is completed with an error and the scene is never
 * touched.
 *
 * Everything that touches the Go bridge or the tool registry lives in
 * rpc_host.cc: this header is installed in the SDK (editor_scene.h pulls it
 * in) and must stay plain C++.
 */
#ifndef MERCURY_EDITOR_RPC_HOST_H
#define MERCURY_EDITOR_RPC_HOST_H

#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace Mercury {

class Console;
class EditorScene;

class RpcHost {
 public:
  RpcHost(EditorScene& scene, Console& console);
  // Stops the server and marks the host dead, so calls still in flight are
  // answered with an error instead of touching the dying scene.
  ~RpcHost();

  // Starts, stops, or restarts the server so it matches the editor settings,
  // and updates the instance descriptor when running.
  void ApplySettings();
  // Updates the instance descriptor and gRPC metadata (e.g. after opening or
  // closing a project) without restarting the server.
  void RefreshMetadata();
  // The server endpoint (http://127.0.0.1:<port>); empty when stopped.
  std::string Url() const;
  bool Running() const;
  // The last start failure, if any; cleared by a successful start.
  std::string LastError() const;
  // Path to this editor's instance descriptor file, or empty when stopped.
  std::filesystem::path InstanceFilePath() const;
  // Stops the server and removes the instance descriptor file.
  void Stop();

  // Reports an active blocking modal dialog (e.g. a native file picker) so
  // incoming RPC tool calls fail fast instead of stalling on the UI thread.
  // Pass an empty string to clear. Thread-safe.
  void SetModalDialog(std::string title);
  std::string ModalDialog() const;

  // UI-thread dispatcher hooks. The editor frontend registers its main-thread
  // registers its main-thread queue via SetDefaultDispatcher; tests can
  // override it temporarily with SetDispatcherForTest.
  using Dispatcher = std::function<void(std::function<void()>)>;
  static void SetDefaultDispatcher(Dispatcher dispatcher);
  static void SetDispatcherForTest(Dispatcher dispatcher);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace Mercury

#endif  // MERCURY_EDITOR_RPC_HOST_H
