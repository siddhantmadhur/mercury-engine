// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>
#include <stb/stb_image.h>
#include <stb/stb_image_write.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <random>
#include <string>
#include <vector>

#include "asset_generated.h"
#include "common_generated.h"
#include "ipc_codec.h"
#include "map_generated.h"
#include "project/cooked_asset.h"
#include "project/project.h"
#include "shm_ring.h"
#include "ui/style_sheet.h"
#include "ui_generated.h"
#include "ui_stylesheet_generated.h"
#include "worker_session.h"
#include "../tests/test_cook_helper.h"

#if !defined(_WIN32)
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#endif

namespace Mercury::runtime_host {
namespace {

namespace fs = std::filesystem;
namespace Fbs = Mercury::Fbs;
using nlohmann::json;

struct TempDir {
  fs::path path;
  TempDir() {
    const auto nonce = std::random_device{}();
    path = fs::temp_directory_path() /
           ("mercury_runtime_host_test_" + std::to_string(nonce));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

// Builds a valid FlatBuffers CookedMap ("MMAP") with a root node and a Cube
// node at `cube_pos` with scale `cube_scale`.
std::vector<uint8_t> BuildCookedCubeMap(uint64_t root_uid, uint64_t cube_uid,
                                        glm::vec3 cube_pos,
                                        glm::vec3 cube_scale) {
  flatbuffers::FlatBufferBuilder fbb(1024);

  mtext::PropertyList tr_props;
  tr_props.Set("position", cube_pos);
  tr_props.Set("rotation", glm::vec3(0.0f, 0.0f, 0.0f));
  tr_props.Set("scale", cube_scale);

  mtext::PropertyList mr_props;
  mr_props.Set("mesh", std::string("cube"));
  mr_props.Set("color", mtext::Color{glm::vec4(0.9f, 0.35f, 0.15f, 1.0f)});
  mr_props.Set("visible", true);

  mtext::PropertyList box_props;
  box_props.Set("size", glm::vec3(1.0f, 1.0f, 1.0f));

  std::vector<flatbuffers::Offset<Fbs::CookedComponent>> cube_comps;
  cube_comps.push_back(Fbs::CreateCookedComponent(
      fbb, fbb.CreateString("Transform"), cooked::Fnv1a64("Transform"),
      cooked::PropertyListToFbs(fbb, tr_props)));
  cube_comps.push_back(Fbs::CreateCookedComponent(
      fbb, fbb.CreateString("MeshRenderer"), cooked::Fnv1a64("MeshRenderer"),
      cooked::PropertyListToFbs(fbb, mr_props)));
  cube_comps.push_back(Fbs::CreateCookedComponent(
      fbb, fbb.CreateString("BoxCollider"), cooked::Fnv1a64("BoxCollider"),
      cooked::PropertyListToFbs(fbb, box_props)));

  std::vector<flatbuffers::Offset<Fbs::CookedNode>> nodes;
  nodes.push_back(Fbs::CreateCookedNodeDirect(fbb, -1, root_uid, "World", "", 0,
                                              true, nullptr, 0, false));
  nodes.push_back(
      Fbs::CreateCookedNode(fbb, 0, cube_uid, fbb.CreateString("HeroCube"),
                            fbb.CreateString("Default"), 0, true,
                            fbb.CreateVector(cube_comps), 0, false));

  auto root =
      Fbs::CreateCookedMapDirect(fbb, 2, "1.0.0", false, &nodes, nullptr);
  Fbs::FinishCookedMapBuffer(fbb, root);

  const uint8_t* ptr = fbb.GetBufferPointer();
  return std::vector<uint8_t>(ptr, ptr + fbb.GetSize());
}

// Builds a CookedStyleSheet ("MUSS") with flex-row container + sized panels.
std::vector<uint8_t> BuildCookedTestStyleSheet(const std::string& res_path,
                                               float left_w, float left_h,
                                               float right_w, float right_h) {
  flatbuffers::FlatBufferBuilder fbb(2048);
  auto src = Fbs::CreateResourceRefDirect(fbb, cooked::Fnv1a64(res_path),
                                          res_path.c_str());

  // Rule 0: #row-container { flex-direction: row; width: 600px; height: 200px;
  // }
  std::vector<flatbuffers::Offset<Fbs::CookedSimpleSelector>> r0_parts = {
      Fbs::CreateCookedSimpleSelectorDirect(fbb, "", "row-container", nullptr,
                                            0, 0)};
  std::vector<flatbuffers::Offset<Fbs::CookedComplexSelector>> r0_sels = {
      Fbs::CreateCookedComplexSelectorDirect(fbb, &r0_parts, nullptr, 10000,
                                             "#row-container")};
  std::vector<flatbuffers::Offset<Fbs::CookedTypedDeclaration>> r0_decls;
  r0_decls.push_back(Fbs::CreateCookedTypedDeclaration(
      fbb, Fbs::StylePropertyId::FlexDirection, Fbs::StyleValue::StyleEnumValue,
      Fbs::CreateStyleEnumValue(fbb,
                                static_cast<int32_t>(UI::FlexDirection::kRow))
          .Union()));
  const Fbs::StyleLength row_w(600.0f, Fbs::LengthUnit::Pixel);
  const Fbs::StyleLength row_h(200.0f, Fbs::LengthUnit::Pixel);
  r0_decls.push_back(Fbs::CreateCookedTypedDeclaration(
      fbb, Fbs::StylePropertyId::Width, Fbs::StyleValue::StyleLengthValue,
      Fbs::CreateStyleLengthValue(fbb, &row_w).Union()));
  r0_decls.push_back(Fbs::CreateCookedTypedDeclaration(
      fbb, Fbs::StylePropertyId::Height, Fbs::StyleValue::StyleLengthValue,
      Fbs::CreateStyleLengthValue(fbb, &row_h).Union()));
  auto rule0 =
      Fbs::CreateCookedStyleRuleDirect(fbb, &r0_sels, &r0_decls, nullptr, 1);

  // Rule 1: #left-panel { width: left_w; height: left_h; background-color: blue
  // }
  std::vector<flatbuffers::Offset<Fbs::CookedSimpleSelector>> r1_parts = {
      Fbs::CreateCookedSimpleSelectorDirect(fbb, "", "left-panel", nullptr, 0,
                                            0)};
  std::vector<flatbuffers::Offset<Fbs::CookedComplexSelector>> r1_sels = {
      Fbs::CreateCookedComplexSelectorDirect(fbb, &r1_parts, nullptr, 10000,
                                             "#left-panel")};
  std::vector<flatbuffers::Offset<Fbs::CookedTypedDeclaration>> r1_decls;
  const Fbs::StyleLength lw(left_w, Fbs::LengthUnit::Pixel);
  const Fbs::StyleLength lh(left_h, Fbs::LengthUnit::Pixel);
  const Fbs::Color lcol(0.2f, 0.4f, 0.9f, 1.0f);
  r1_decls.push_back(Fbs::CreateCookedTypedDeclaration(
      fbb, Fbs::StylePropertyId::Width, Fbs::StyleValue::StyleLengthValue,
      Fbs::CreateStyleLengthValue(fbb, &lw).Union()));
  r1_decls.push_back(Fbs::CreateCookedTypedDeclaration(
      fbb, Fbs::StylePropertyId::Height, Fbs::StyleValue::StyleLengthValue,
      Fbs::CreateStyleLengthValue(fbb, &lh).Union()));
  r1_decls.push_back(Fbs::CreateCookedTypedDeclaration(
      fbb, Fbs::StylePropertyId::BackgroundColor,
      Fbs::StyleValue::StyleColorValue,
      Fbs::CreateStyleColorValue(fbb, &lcol).Union()));
  auto rule1 =
      Fbs::CreateCookedStyleRuleDirect(fbb, &r1_sels, &r1_decls, nullptr, 2);

  // Rule 2: #right-panel { width: right_w; height: right_h; background-color:
  // red }
  std::vector<flatbuffers::Offset<Fbs::CookedSimpleSelector>> r2_parts = {
      Fbs::CreateCookedSimpleSelectorDirect(fbb, "", "right-panel", nullptr, 0,
                                            0)};
  std::vector<flatbuffers::Offset<Fbs::CookedComplexSelector>> r2_sels = {
      Fbs::CreateCookedComplexSelectorDirect(fbb, &r2_parts, nullptr, 10000,
                                             "#right-panel")};
  std::vector<flatbuffers::Offset<Fbs::CookedTypedDeclaration>> r2_decls;
  const Fbs::StyleLength rw(right_w, Fbs::LengthUnit::Pixel);
  const Fbs::StyleLength rh(right_h, Fbs::LengthUnit::Pixel);
  const Fbs::StyleLength zero_px(0.0f, Fbs::LengthUnit::Pixel);
  const Fbs::Color rcol(0.9f, 0.25f, 0.2f, 1.0f);
  r2_decls.push_back(Fbs::CreateCookedTypedDeclaration(
      fbb, Fbs::StylePropertyId::Width, Fbs::StyleValue::StyleLengthValue,
      Fbs::CreateStyleLengthValue(fbb, &rw).Union()));
  r2_decls.push_back(Fbs::CreateCookedTypedDeclaration(
      fbb, Fbs::StylePropertyId::Height, Fbs::StyleValue::StyleLengthValue,
      Fbs::CreateStyleLengthValue(fbb, &rh).Union()));
  r2_decls.push_back(Fbs::CreateCookedTypedDeclaration(
      fbb, Fbs::StylePropertyId::MarginLeft, Fbs::StyleValue::StyleLengthValue,
      Fbs::CreateStyleLengthValue(fbb, &zero_px).Union()));
  r2_decls.push_back(Fbs::CreateCookedTypedDeclaration(
      fbb, Fbs::StylePropertyId::MarginTop, Fbs::StyleValue::StyleLengthValue,
      Fbs::CreateStyleLengthValue(fbb, &zero_px).Union()));
  r2_decls.push_back(Fbs::CreateCookedTypedDeclaration(
      fbb, Fbs::StylePropertyId::BackgroundColor,
      Fbs::StyleValue::StyleColorValue,
      Fbs::CreateStyleColorValue(fbb, &rcol).Union()));
  auto rule2 =
      Fbs::CreateCookedStyleRuleDirect(fbb, &r2_sels, &r2_decls, nullptr, 3);

  std::vector<flatbuffers::Offset<Fbs::CookedStyleRule>> rules = {rule0, rule1,
                                                                  rule2};
  auto root = Fbs::CreateCookedStyleSheetDirect(fbb, 1, src, nullptr, &rules);
  Fbs::FinishCookedStyleSheetBuffer(fbb, root);

  const uint8_t* ptr = fbb.GetBufferPointer();
  return std::vector<uint8_t>(ptr, ptr + fbb.GetSize());
}

// Builds a CookedVisualTree ("MUIX") with row-container -> (left-panel,
// right-panel).
std::vector<uint8_t> BuildCookedTestUxml(const std::string& res_path,
                                         const std::string& sheet_path) {
  flatbuffers::FlatBufferBuilder fbb(1024);
  auto src = Fbs::CreateResourceRefDirect(fbb, cooked::Fnv1a64(res_path),
                                          res_path.c_str());
  auto sheet_ref = Fbs::CreateResourceRefDirect(
      fbb, cooked::Fnv1a64(sheet_path), sheet_path.c_str());
  std::vector<flatbuffers::Offset<Fbs::ResourceRef>> root_sheets = {sheet_ref};

  std::vector<flatbuffers::Offset<Fbs::CookedUxmlAttribute>> row_attrs = {
      Fbs::CreateCookedUxmlAttributeDirect(fbb, "name", "row-container")};
  std::vector<flatbuffers::Offset<Fbs::CookedUxmlAttribute>> left_attrs = {
      Fbs::CreateCookedUxmlAttributeDirect(fbb, "name", "left-panel")};
  std::vector<flatbuffers::Offset<Fbs::CookedUxmlAttribute>> right_attrs = {
      Fbs::CreateCookedUxmlAttributeDirect(fbb, "name", "right-panel"),
      Fbs::CreateCookedUxmlAttributeDirect(fbb, "text", "Play")};

  std::vector<flatbuffers::Offset<Fbs::CookedUxmlNode>> nodes;
  // 0: UXML document root
  nodes.push_back(Fbs::CreateCookedUxmlNodeDirect(
      fbb, -1, "UXML", nullptr, &root_sheets, nullptr, nullptr, nullptr, 1));
  // 1: row-container
  nodes.push_back(Fbs::CreateCookedUxmlNodeDirect(fbb, 0, "VisualElement",
                                                  &row_attrs, nullptr, nullptr,
                                                  nullptr, nullptr, 2));
  // 2: left-panel
  nodes.push_back(Fbs::CreateCookedUxmlNodeDirect(fbb, 1, "VisualElement",
                                                  &left_attrs, nullptr, nullptr,
                                                  nullptr, nullptr, 3));
  // 3: right-panel (Button so it can be hovered/clicked in Preview Mode)
  nodes.push_back(Fbs::CreateCookedUxmlNodeDirect(
      fbb, 1, "Button", &right_attrs, nullptr, nullptr, nullptr, nullptr, 4));

  auto root = Fbs::CreateCookedVisualTreeDirect(fbb, 1, src, nullptr, &nodes);
  Fbs::FinishCookedVisualTreeBuffer(fbb, root);

  const uint8_t* ptr = fbb.GetBufferPointer();
  return std::vector<uint8_t>(ptr, ptr + fbb.GetSize());
}

std::vector<uint8_t> BuildCookedMaterialAsset(const std::string& res_path,
                                              glm::vec4 color, float metallic) {
  flatbuffers::FlatBufferBuilder fbb(512);
  auto ref = Fbs::CreateResourceRefDirect(fbb, cooked::Fnv1a64(res_path),
                                          res_path.c_str());
  mtext::PropertyList props;
  props.Set("color", mtext::Color{color});
  props.Set("metallic", static_cast<double>(metallic));
  props.Set("smoothness", 0.75);
  auto props_fbs = cooked::PropertyListToFbs(fbb, props);

  auto root =
      Fbs::CreateCookedAsset(fbb, 2, fbb.CreateString("Material"),
                             cooked::Fnv1a64("Material"), ref, props_fbs, 0);
  Fbs::FinishCookedAssetBuffer(fbb, root);
  const uint8_t* ptr = fbb.GetBufferPointer();
  return std::vector<uint8_t>(ptr, ptr + fbb.GetSize());
}

void WriteMinimalWavFile(const fs::path& path, uint32_t sample_rate = 22050,
                         uint32_t num_samples = 2205) {
  fs::create_directories(path.parent_path());
  const uint16_t channels = 1;
  const uint16_t bits_per_sample = 16;
  const uint32_t data_bytes = num_samples * channels * (bits_per_sample / 8);
  const uint32_t riff_size = 36 + data_bytes;
  const uint32_t byte_rate = sample_rate * channels * (bits_per_sample / 8);
  const uint16_t block_align = channels * (bits_per_sample / 8);

  std::ofstream out(path, std::ios::binary);
  ASSERT_TRUE(out.good());
  auto w32 = [&](uint32_t v) {
    out.write(reinterpret_cast<const char*>(&v), 4);
  };
  auto w16 = [&](uint16_t v) {
    out.write(reinterpret_cast<const char*>(&v), 2);
  };

  out.write("RIFF", 4);
  w32(riff_size);
  out.write("WAVE", 4);
  out.write("fmt ", 4);
  w32(16);
  w16(1);  // PCM
  w16(channels);
  w32(sample_rate);
  w32(byte_rate);
  w16(block_align);
  w16(bits_per_sample);
  out.write("data", 4);
  w32(data_bytes);
  for (uint32_t i = 0; i < num_samples; ++i) {
    const double t = static_cast<double>(i) / static_cast<double>(sample_rate);
    const int16_t sample =
        static_cast<int16_t>(std::sin(2.0 * 3.1415926535 * 440.0 * t) * 8000.0);
    out.write(reinterpret_cast<const char*>(&sample), 2);
  }
  ASSERT_TRUE(out.good());
}

void WriteTestPngFile(const fs::path& path, int w, int h) {
  fs::create_directories(path.parent_path());
  std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4u, 255);
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      uint8_t* p = rgba.data() + (static_cast<size_t>(y) * w + x) * 4u;
      p[0] = static_cast<uint8_t>((x * 255) / std::max(1, w - 1));
      p[1] = static_cast<uint8_t>((y * 255) / std::max(1, h - 1));
      p[2] = 180;
      p[3] = 255;
    }
  }
  ASSERT_NE(stbi_write_png(path.string().c_str(), w, h, 4, rgba.data(), w * 4),
            0);
}

#if !defined(_WIN32)

// Real IPC test harness that spawns the compiled `mercury_runtime_host` binary
// and speaks the exact 5-byte-framed MessagePack wire protocol over AF_UNIX.
class RealIpcHarness {
 public:
  RealIpcHarness() = default;
  ~RealIpcHarness() { Stop(); }

  bool Start(std::string& out_error) {
    const auto nonce = std::random_device{}();
    sock_path_ = fs::temp_directory_path() /
                 ("mrh_ipc_" + std::to_string(nonce) + ".sock");
    std::error_code ec;
    fs::remove(sock_path_, ec);

    listen_fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      out_error = "socket failed";
      return false;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const std::string sp = sock_path_.string();
    if (sp.size() >= sizeof(addr.sun_path)) {
      out_error = "socket path too long";
      return false;
    }
    std::memcpy(addr.sun_path, sp.data(), sp.size() + 1);
    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) <
        0) {
      out_error = "bind failed";
      return false;
    }
    if (listen(listen_fd_, 4) < 0) {
      out_error = "listen failed";
      return false;
    }

    child_pid_ = fork();
    if (child_pid_ < 0) {
      out_error = "fork failed";
      return false;
    }
    if (child_pid_ == 0) {
      // Child process: exec mercury_runtime_host.
      // Force offline audio in tests so CI never blocks on audio device init.
      setenv("MERCURY_AUDIO_NO_DEVICE", "1", 1);
      const char* bin = MERCURY_RUNTIME_HOST_BIN;
      execl(bin, bin, "--ipc-endpoint", sp.c_str(), nullptr);
      _exit(127);
    }

    conn_fd_ = accept(listen_fd_, nullptr, nullptr);
    if (conn_fd_ < 0) {
      out_error = "accept failed";
      return false;
    }
    return true;
  }

  void Stop() {
    if (conn_fd_ >= 0) {
      close(conn_fd_);
      conn_fd_ = -1;
    }
    if (listen_fd_ >= 0) {
      close(listen_fd_);
      listen_fd_ = -1;
    }
    if (child_pid_ > 0) {
      int status = 0;
      pid_t r = waitpid(child_pid_, &status, WNOHANG);
      if (r == 0) {
        usleep(100000);
        r = waitpid(child_pid_, &status, WNOHANG);
      }
      if (r == 0) {
        kill(child_pid_, SIGTERM);
        waitpid(child_pid_, &status, 0);
      }
      child_pid_ = -1;
    }
    if (!sock_path_.empty()) {
      std::error_code ec;
      fs::remove(sock_path_, ec);
      sock_path_.clear();
    }
  }

  struct ReceivedFrame {
    json payload;
    int fd = -1;
  };

  bool SendRaw(const json& msg) {
    std::vector<uint8_t> payload = json::to_msgpack(msg);
    uint8_t hdr[5];
    const uint32_t len = static_cast<uint32_t>(payload.size());
    hdr[0] = static_cast<uint8_t>(len & 0xFFu);
    hdr[1] = static_cast<uint8_t>((len >> 8) & 0xFFu);
    hdr[2] = static_cast<uint8_t>((len >> 16) & 0xFFu);
    hdr[3] = static_cast<uint8_t>((len >> 24) & 0xFFu);
    hdr[4] = 0;
    return WriteAll(hdr, 5) && WriteAll(payload.data(), payload.size());
  }

  bool RecvRaw(ReceivedFrame& out) {
    out = ReceivedFrame{};
    uint8_t hdr[5] = {};
    if (!ReadExact(hdr, 5, out.fd)) return false;
    const uint32_t len = static_cast<uint32_t>(hdr[0]) |
                         (static_cast<uint32_t>(hdr[1]) << 8) |
                         (static_cast<uint32_t>(hdr[2]) << 16) |
                         (static_cast<uint32_t>(hdr[3]) << 24);
    std::vector<uint8_t> buf(len);
    if (len > 0 && !ReadExact(buf.data(), len, out.fd)) {
      if (out.fd >= 0) close(out.fd);
      out.fd = -1;
      return false;
    }
    out.payload = json::from_msgpack(buf, true, false);
    return !out.payload.is_discarded();
  }

  // Sends a request and collects all intervening events until the matching
  // response arrives.
  bool Call(const std::string& method, json params, json& out_resp,
            std::vector<ReceivedFrame>& out_events) {
    out_events.clear();
    const uint64_t id = ++next_id_;
    const json req{
        {"kind", "req"},
        {"id", id},
        {"method", method},
        {"params", std::move(params)},
    };
    if (!SendRaw(req)) return false;
    while (true) {
      ReceivedFrame frame;
      if (!RecvRaw(frame)) return false;
      const std::string kind = frame.payload.value("kind", "");
      if (kind == "event") {
        out_events.push_back(std::move(frame));
        continue;
      }
      if (frame.fd >= 0) close(frame.fd);
      if (kind == "resp" && frame.payload.value("id", uint64_t{0}) == id) {
        out_resp = std::move(frame.payload);
        return true;
      }
    }
  }

 private:
  bool WriteAll(const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
      ssize_t n = send(conn_fd_, data + sent, len - sent, 0);
      if (n <= 0) return false;
      sent += static_cast<size_t>(n);
    }
    return true;
  }

  bool ReadExact(uint8_t* dst, size_t len, int& out_fd) {
    size_t total = 0;
    union {
      char buf[CMSG_SPACE(sizeof(int) * 4)];
      cmsghdr align;
    } cmsg_buf{};
    while (total < len) {
      iovec iov{dst + total, len - total};
      msghdr msg{};
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      msg.msg_control = cmsg_buf.buf;
      msg.msg_controllen = sizeof(cmsg_buf.buf);
      ssize_t n = recvmsg(conn_fd_, &msg, 0);
      if (n <= 0) return false;
      for (cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm != nullptr;
           cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
          int fd = -1;
          std::memcpy(&fd, CMSG_DATA(cm), sizeof(int));
          if (fd >= 0) {
            if (out_fd < 0) {
              out_fd = fd;
            } else {
              close(fd);
            }
          }
        }
      }
      total += static_cast<size_t>(n);
    }
    return true;
  }

  fs::path sock_path_;
  int listen_fd_ = -1;
  int conn_fd_ = -1;
  pid_t child_pid_ = -1;
  uint64_t next_id_ = 0;
};

void CloseEventFds(std::vector<RealIpcHarness::ReceivedFrame>& events) {
  for (auto& ev : events) {
    if (ev.fd >= 0) {
      close(ev.fd);
      ev.fd = -1;
    }
  }
}

TEST(RuntimeHostIpcTest, CompletePhase6ProtocolOverRealIpc) {
  TempDir tmp;
  auto proj = Project::Create(tmp.path / "test_proj.mproj", "RuntimeHostTest");
  ASSERT_TRUE(proj->Save());

  // Create test material, texture, and audio clip in the project.
  const fs::path mat_path = tmp.path / "materials" / "red.masset";
  fs::create_directories(mat_path.parent_path());
  {
    std::ofstream mf(mat_path);
    mf << "[masset]\n"
       << "format = 2\n"
       << "type = \"Material\"\n"
       << "\n"
       << "[masset.props]\n"
       << "color = { color = [0.9, 0.2, 0.1, 1.0] }\n"
       << "metallic = 0.4\n"
       << "smoothness = 0.7\n";
  }
  WriteTestPngFile(tmp.path / "textures" / "checker.png", 32, 32);
  WriteMinimalWavFile(tmp.path / "audio" / "beep.wav", 22050, 2205);

  std::string cook_err;
  ASSERT_TRUE(Mercury::test::CookProject(tmp.path, &cook_err, true))
      << cook_err;

  RealIpcHarness ipc;
  std::string err;
  ASSERT_TRUE(ipc.Start(err)) << err;

  json resp;
  std::vector<RealIpcHarness::ReceivedFrame> events;

  // 1. Handshake & Ping (Phase 0)
  ASSERT_TRUE(ipc.Call("Handshake",
                       json{{"protocol_version", 1},
                            {"editor_pid", static_cast<uint32_t>(getpid())},
                            {"transport", "shm"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_EQ(resp["result"]["transport"], "shm");

  ASSERT_TRUE(ipc.Call("Ping", json{{"nonce", 98765}}, resp, events));
  ASSERT_TRUE(resp.value("ok", false));
  EXPECT_EQ(resp["result"]["nonce"], 98765);

  // 2. SetProjectRoot
  ASSERT_TRUE(ipc.Call(
      "SetProjectRoot",
      json{{"project_root", tmp.path.string()}, {"cooked_profile", "desktop"}},
      resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_EQ(resp["result"]["project_name"], "RuntimeHostTest");
  EXPECT_TRUE(resp["result"]["has_mproj"].get<bool>());

  // 3. LoadCookedMap (real FlatBuffers "MMAP" over MessagePack bin)
  const uint64_t kRootUid = 100;
  const uint64_t kCubeUid = 200;
  auto map_bytes =
      BuildCookedCubeMap(kRootUid, kCubeUid, glm::vec3(0.0f, 0.0f, 0.0f),
                         glm::vec3(2.0f, 2.0f, 2.0f));
  ASSERT_TRUE(ipc.Call("LoadCookedMap",
                       json{{"flatbuf_bytes", MakeBinary(map_bytes)},
                            {"map_path", "res://maps/test.mmap"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_EQ(resp["result"]["node_count"], 2);
  EXPECT_EQ(resp["result"]["root_uid"], kRootUid);

  // 4. GetNodeBounds: 2x2x2 cube centered at origin -> [-1,-1,-1]..[1,1,1]
  ASSERT_TRUE(ipc.Call("GetNodeBounds", json{{"uids", json::array({kCubeUid})}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  ASSERT_EQ(resp["result"]["bounds"].size(), 1u);
  EXPECT_TRUE(resp["result"]["bounds"][0]["valid"].get<bool>());
  EXPECT_NEAR(resp["result"]["bounds"][0]["min"][0].get<float>(), -1.0f, 1e-3f);
  EXPECT_NEAR(resp["result"]["bounds"][0]["max"][0].get<float>(), 1.0f, 1e-3f);

  // 5. ApplySceneDelta: transform-only fast path moving cube to (5, 0, 0)
  ASSERT_TRUE(ipc.Call(
      "ApplySceneDelta",
      json{
          {"set_transforms",
           json::array({json{{"uid", kCubeUid},
                             {"position", json::array({5.0f, 0.0f, 0.0f})}}})}},
      resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_TRUE(resp["result"]["fast_path"].get<bool>());
  EXPECT_EQ(resp["result"]["applied_transforms"], 1);

  ASSERT_TRUE(ipc.Call("GetNodeBounds", json{{"uids", json::array({kCubeUid})}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false));
  EXPECT_NEAR(resp["result"]["bounds"][0]["min"][0].get<float>(), 4.0f, 1e-3f);
  EXPECT_NEAR(resp["result"]["bounds"][0]["max"][0].get<float>(), 6.0f, 1e-3f);

  // 6. ApplySceneDelta: structural add + update + remove
  const uint64_t kSecondUid = 300;
  ASSERT_TRUE(ipc.Call(
      "ApplySceneDelta",
      json{{"nodes_added",
            json::array({json{
                {"uid", kSecondUid},
                {"parent_uid", kRootUid},
                {"name", "TargetBox"},
                {"components",
                 json::array({
                     json{{"type", "Transform"},
                          {"properties",
                           {{"position", json::array({0.0f, 0.0f, 0.0f})},
                            {"scale", json::array({2.0f, 2.0f, 2.0f})}}}},
                     json{{"type", "MeshRenderer"},
                          {"properties", {{"mesh", "cube"}}}},
                 })},
            }})}},
      resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_EQ(resp["result"]["applied_added"], 1);
  EXPECT_EQ(resp["result"]["node_count"], 3);

  // 7. SetSelectedUid
  ASSERT_TRUE(
      ipc.Call("SetSelectedUid", json{{"uid", kSecondUid}}, resp, events));
  ASSERT_TRUE(resp.value("ok", false));
  EXPECT_TRUE(resp["result"]["found"].get<bool>());

  // 8. Raycast: ray along -Z from (0, 0, 10) hits TargetBox at (0, 0, 1),
  // normal (0, 0, 1)
  ASSERT_TRUE(ipc.Call("Raycast",
                       json{{"origin", json::array({0.0f, 0.0f, 10.0f})},
                            {"dir", json::array({0.0f, 0.0f, -1.0f})},
                            {"max_distance", 100.0f}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  ASSERT_FALSE(resp["result"]["hit"].is_null());
  EXPECT_EQ(resp["result"]["hit"]["uid"], kSecondUid);
  EXPECT_NEAR(resp["result"]["hit"]["distance"].get<float>(), 9.0f, 1e-2f);
  EXPECT_NEAR(resp["result"]["hit"]["point"][2].get<float>(), 1.0f, 1e-2f);
  EXPECT_NEAR(resp["result"]["hit"]["normal"][2].get<float>(), 1.0f, 1e-2f);

  // Raycast with exclude_uids misses TargetBox
  ASSERT_TRUE(ipc.Call("Raycast",
                       json{{"origin", json::array({0.0f, 0.0f, 10.0f})},
                            {"dir", json::array({0.0f, 0.0f, -1.0f})},
                            {"exclude_uids", json::array({kSecondUid})}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false));
  EXPECT_TRUE(resp["result"]["hit"].is_null());

  // 9. ResizeSurface + SetCamera + PickAt + RenderFrame
  ASSERT_TRUE(ipc.Call("ResizeSurface",
                       json{{"surface", "main_viewport"},
                            {"width", 320},
                            {"height", 180},
                            {"scale_factor", 1.0}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].payload["event"], "SurfaceAllocated");
  ASSERT_GE(events[0].fd, 0);
  const int main_shm_fd = events[0].fd;
  events[0].fd = -1;
  CloseEventFds(events);

  // Aim camera from (0, 0, 6) straight at TargetBox at origin
  ASSERT_TRUE(ipc.Call("SetCamera",
                       json{{"surface", "main_viewport"},
                            {"position", json::array({0.0f, 0.0f, 6.0f})},
                            {"target", json::array({0.0f, 0.0f, 0.0f})},
                            {"fov", 60.0f},
                            {"render_mode", "lit"},
                            {"render_immediately", true}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_TRUE(resp["result"]["rendered"].get<bool>());
  bool saw_frame_ready = false;
  uint64_t rendered_checksum = 0;
  uint32_t rendered_slot = 0;
  for (const auto& ev : events) {
    if (ev.payload["event"] == "FrameReady") {
      saw_frame_ready = true;
      rendered_checksum = ev.payload["data"]["checksum"].get<uint64_t>();
      rendered_slot = ev.payload["data"]["slot"].get<uint32_t>();
    }
  }
  CloseEventFds(events);
  EXPECT_TRUE(saw_frame_ready);
  EXPECT_NE(rendered_checksum, 0u);

  // Verify the SHM slot pixels match the exact FrameReady checksum!
  const size_t slot_bytes = 320u * 180u * 4u;
  void* mapped =
      mmap(nullptr, slot_bytes * 3u, PROT_READ, MAP_SHARED, main_shm_fd, 0);
  ASSERT_NE(mapped, MAP_FAILED);
  const uint8_t* slot_ptr =
      static_cast<const uint8_t*>(mapped) + rendered_slot * slot_bytes;
  uint64_t computed_hash =
      Fnv1a64Update(kFnv1a64OffsetBasis, slot_ptr, slot_bytes);
  EXPECT_EQ(computed_hash, rendered_checksum);
  munmap(mapped, slot_bytes * 3u);
  close(main_shm_fd);

  // PickAt center of 320x180 viewport hits TargetBox!
  ASSERT_TRUE(
      ipc.Call("PickAt", json{{"x", 160.0f}, {"y", 90.0f}}, resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  ASSERT_FALSE(resp["result"]["uid"].is_null());
  EXPECT_EQ(resp["result"]["uid"], kSecondUid);

  // PickAt top-left corner misses
  ASSERT_TRUE(ipc.Call("PickAt", json{{"x", 2.0f}, {"y", 2.0f}}, resp, events));
  ASSERT_TRUE(resp.value("ok", false));
  EXPECT_TRUE(resp["result"]["uid"].is_null());

  // 10. CaptureViewport -> valid PNG magic header & decodable dimensions!
  ASSERT_TRUE(ipc.Call("CaptureViewport",
                       json{{"width", 160}, {"height", 90}, {"format", "png"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  std::vector<uint8_t> png_bytes;
  ASSERT_TRUE(ExtractBinary(resp["result"]["png_bytes"], png_bytes));
  ASSERT_GE(png_bytes.size(), 8u);
  static constexpr uint8_t kPngMagic[8] = {0x89, 'P',  'N',  'G',
                                           0x0D, 0x0A, 0x1A, 0x0A};
  EXPECT_EQ(std::memcmp(png_bytes.data(), kPngMagic, 8), 0);
  int dec_w = 0, dec_h = 0, dec_c = 0;
  stbi_uc* decoded = stbi_load_from_memory(png_bytes.data(),
                                           static_cast<int>(png_bytes.size()),
                                           &dec_w, &dec_h, &dec_c, 4);
  ASSERT_NE(decoded, nullptr);
  EXPECT_EQ(dec_w, 160);
  EXPECT_EQ(dec_h, 90);
  stbi_image_free(decoded);

  // 11. LoadCookedUi -> REAL Yoga flexbox layout rects + UiPreviewPointer/Key!
  ASSERT_TRUE(
      ipc.Call("ResizeSurface",
               json{{"surface", "ui_builder"}, {"width", 600}, {"height", 200}},
               resp, events));
  ASSERT_TRUE(resp.value("ok", false));
  CloseEventFds(events);

  auto uss_bytes = BuildCookedTestStyleSheet("res://ui/hud.uss", 200.0f, 100.0f,
                                             300.0f, 100.0f);
  auto uxml_bytes =
      BuildCookedTestUxml("res://ui/hud.uxml", "res://ui/hud.uss");
  ASSERT_TRUE(ipc.Call("LoadCookedUi",
                       json{{"uxml_fb", MakeBinary(uxml_bytes)},
                            {"uss_fbs", json::array({MakeBinary(uss_bytes)})},
                            {"canvas_w", 600},
                            {"canvas_h", 200}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  CloseEventFds(events);
  EXPECT_TRUE(resp["result"]["rendered"].get<bool>());

  const auto& rects = resp["result"]["layout_rects"];
  ASSERT_EQ(rects.size(), 3u) << rects.dump();
  // 0: row-container (0, 0, 600, 200, depth 0)
  EXPECT_EQ(rects[0]["name"], "row-container");
  EXPECT_EQ(rects[0]["depth"], 0);
  EXPECT_NEAR(rects[0]["width"].get<float>(), 600.0f, 0.5f);
  EXPECT_NEAR(rects[0]["height"].get<float>(), 200.0f, 0.5f);
  // 1: left-panel (0, 0, 200, 100, depth 1)
  EXPECT_EQ(rects[1]["name"], "left-panel");
  EXPECT_EQ(rects[1]["depth"], 1);
  EXPECT_NEAR(rects[1]["x"].get<float>(), 0.0f, 0.5f);
  EXPECT_NEAR(rects[1]["y"].get<float>(), 0.0f, 0.5f);
  EXPECT_NEAR(rects[1]["width"].get<float>(), 200.0f, 0.5f);
  EXPECT_NEAR(rects[1]["height"].get<float>(), 100.0f, 0.5f);
  // 2: right-panel (200, 0, 300, 100, depth 1 — Yoga flex-direction: row!)
  EXPECT_EQ(rects[2]["name"], "right-panel");
  EXPECT_EQ(rects[2]["depth"], 1);
  EXPECT_NEAR(rects[2]["x"].get<float>(), 200.0f, 0.5f);
  EXPECT_NEAR(rects[2]["y"].get<float>(), 0.0f, 0.5f);
  EXPECT_NEAR(rects[2]["width"].get<float>(), 300.0f, 0.5f);
  EXPECT_NEAR(rects[2]["height"].get<float>(), 100.0f, 0.5f);

  // UiPreviewPointer hovering over right-panel (x=250, y=50)
  ASSERT_TRUE(ipc.Call("UiPreviewPointer",
                       json{{"kind", "move"}, {"x", 250.0f}, {"y", 50.0f}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  CloseEventFds(events);
  EXPECT_EQ(resp["result"]["hovered_name"], "right-panel");

  ASSERT_TRUE(ipc.Call("UiPreviewKey",
                       json{{"key", 258}, {"mods", 0}, {"pressed", true}}, resp,
                       events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  CloseEventFds(events);

  // 12. ReloadCookedAsset: in-memory Material ("MAST") + StyleSheet ("MUSS")
  auto cooked_mat = BuildCookedMaterialAsset(
      "res://materials/red.masset", glm::vec4(0.1f, 0.9f, 0.2f, 1.0f), 0.8f);
  ASSERT_TRUE(ipc.Call("ReloadCookedAsset",
                       json{{"res_path", "res://materials/red.masset"},
                            {"data", MakeBinary(cooked_mat)}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_EQ(resp["result"]["kind"], "Material");

  // 13. InspectAsset: material, texture, and audio clip
  ASSERT_TRUE(ipc.Call("InspectAsset",
                       json{{"res_path", "res://materials/red.masset"}}, resp,
                       events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_EQ(resp["result"]["metadata"]["type"], "Material");

  ASSERT_TRUE(ipc.Call("InspectAsset",
                       json{{"res_path", "res://textures/checker.png"}}, resp,
                       events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_EQ(resp["result"]["metadata"]["width"], 32);
  EXPECT_EQ(resp["result"]["metadata"]["height"], 32);

  ASSERT_TRUE(ipc.Call("InspectAsset",
                       json{{"res_path", "res://audio/beep.wav"}}, resp,
                       events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_EQ(resp["result"]["metadata"]["sample_rate"], 22050);
  EXPECT_EQ(resp["result"]["metadata"]["channels"], 1);

  // 14. RenderAssetPreview (material orb + texture -> valid PNG)
  ASSERT_TRUE(ipc.Call("RenderAssetPreview",
                       json{{"res_path", "res://materials/red.masset"},
                            {"yaw", 35.0f},
                            {"pitch", -20.0f},
                            {"zoom", 1.0f},
                            {"width", 64},
                            {"height", 64}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  std::vector<uint8_t> preview_png;
  ASSERT_TRUE(ExtractBinary(resp["result"]["png_bytes"], preview_png));
  ASSERT_GE(preview_png.size(), 8u);
  EXPECT_EQ(std::memcmp(preview_png.data(), kPngMagic, 8), 0);

  // 15. PreviewAudioClip + StopAudioPreview
  ASSERT_TRUE(ipc.Call("PreviewAudioClip",
                       json{{"res_path", "res://audio/beep.wav"},
                            {"volume", 0.5f},
                            {"loop", false}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_GT(resp["result"]["duration"].get<float>(), 0.05f);

  ASSERT_TRUE(ipc.Call("StopAudioPreview", json::object(), resp, events));
  ASSERT_TRUE(resp.value("ok", false));
  EXPECT_TRUE(resp["result"]["stopped"].get<bool>());

  // 16. BakeLightProbes (fast settings -> BakeProgress events + MGI3 bytes)
  ASSERT_TRUE(ipc.Call("BakeLightProbes",
                       json{{"min_spacing", 2.0f},
                            {"max_bricks", 16},
                            {"rays_per_probe", 16},
                            {"bounces", 1},
                            {"fit_density", 1.0f},
                            {"fit_rays", 16}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  bool saw_progress = false;
  for (const auto& ev : events) {
    if (ev.payload["event"] == "BakeProgress") saw_progress = true;
  }
  CloseEventFds(events);
  EXPECT_TRUE(saw_progress);
  EXPECT_GT(resp["result"]["probes_count"].get<uint64_t>(), 0u);
  std::vector<uint8_t> mgi_bytes;
  ASSERT_TRUE(ExtractBinary(resp["result"]["cooked_bytes"], mgi_bytes));
  ASSERT_GE(mgi_bytes.size(), 56u);
  EXPECT_EQ(std::memcmp(mgi_bytes.data(), "MGI3", 4), 0);

  // 17. RenderFrame on camera_preview surface + CaptureViewport camera_override
  //     + RenderAssetPreview on texture + ApplySceneDelta update & remove
  ASSERT_TRUE(ipc.Call(
      "ResizeSurface",
      json{{"surface", "camera_preview"}, {"width", 160}, {"height", 90}}, resp,
      events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  CloseEventFds(events);

  ASSERT_TRUE(ipc.Call("RenderFrame", json{{"surface", "camera_preview"}}, resp,
                       events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_NE(resp["result"]["checksum"].get<uint64_t>(), 0u);
  CloseEventFds(events);

  ASSERT_TRUE(ipc.Call("CaptureViewport",
                       json{{"width", 128},
                            {"height", 72},
                            {"format", "png"},
                            {"camera_override",
                             json{{"position", json::array({0.0f, 3.0f, 8.0f})},
                                  {"target", json::array({0.0f, 0.0f, 0.0f})},
                                  {"render_mode", "wireframe"}}}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  std::vector<uint8_t> override_png;
  ASSERT_TRUE(ExtractBinary(resp["result"]["png_bytes"], override_png));
  ASSERT_GE(override_png.size(), 8u);
  EXPECT_EQ(std::memcmp(override_png.data(), kPngMagic, 8), 0);

  ASSERT_TRUE(ipc.Call("RenderAssetPreview",
                       json{{"res_path", "res://textures/checker.png"},
                            {"width", 64},
                            {"height", 64}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  std::vector<uint8_t> tex_preview_png;
  ASSERT_TRUE(ExtractBinary(resp["result"]["png_bytes"], tex_preview_png));
  ASSERT_GE(tex_preview_png.size(), 8u);
  EXPECT_EQ(std::memcmp(tex_preview_png.data(), kPngMagic, 8), 0);

  ASSERT_TRUE(ipc.Call(
      "ApplySceneDelta",
      json{{"nodes_updated",
            json::array({json{{"uid", kCubeUid}, {"name", "RenamedCube"}}})},
           {"nodes_removed", json::array({kSecondUid})}},
      resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_EQ(resp["result"]["applied_updated"], 1);
  EXPECT_EQ(resp["result"]["applied_removed"], 1);
  EXPECT_EQ(resp["result"]["node_count"], 2);

  // 18. Shutdown cleanly
  ASSERT_TRUE(ipc.Call("Shutdown", json::object(), resp, events));
  ASSERT_TRUE(resp.value("ok", false));
  CloseEventFds(events);
}

TEST(RuntimeHostSessionTest, RejectsInvalidInputsCleanly) {
  std::vector<json> sent;
  WorkerSession session([&](const json& msg, int, std::string&) {
    sent.push_back(msg);
    return true;
  });

  bool should_exit = false;
  std::string err;

  // Unknown method
  ASSERT_TRUE(session.HandleRequest(
      json{{"kind", "req"}, {"id", 1}, {"method", "NoSuchMethod"}}, should_exit,
      err));
  ASSERT_FALSE(should_exit);
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_FALSE(sent.back().value("ok", true));

  // Corrupted CookedMap buffer
  sent.clear();
  ASSERT_TRUE(session.HandleRequest(
      json{{"kind", "req"},
           {"id", 2},
           {"method", "LoadCookedMap"},
           {"params", {{"flatbuf_bytes", MakeBinary({1, 2, 3, 4})}}}},
      should_exit, err));
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_FALSE(sent.back().value("ok", true));

  // Corrupted CookedVisualTree buffer
  sent.clear();
  ASSERT_TRUE(session.HandleRequest(
      json{{"kind", "req"},
           {"id", 3},
           {"method", "LoadCookedUi"},
           {"params", {{"uxml_fb", MakeBinary({9, 8, 7, 6})}}}},
      should_exit, err));
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_FALSE(sent.back().value("ok", true));

  // Zero-length Raycast direction
  sent.clear();
  ASSERT_TRUE(
      session.HandleRequest(json{{"kind", "req"},
                                 {"id", 4},
                                 {"method", "Raycast"},
                                 {"params",
                                  {{"origin", json::array({0.0f, 0.0f, 0.0f})},
                                   {"dir", json::array({0.0f, 0.0f, 0.0f})}}}},
                            should_exit, err));
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_FALSE(sent.back().value("ok", true));

  // Handshake negotiates skip_frame_checksum cleanly
  sent.clear();
  ASSERT_TRUE(session.HandleRequest(json{{"kind", "req"},
                                         {"id", 5},
                                         {"method", "Handshake"},
                                         {"params",
                                          {{"protocol_version", 1},
                                           {"transport", "shm"},
                                           {"skip_frame_checksum", true}}}},
                                    should_exit, err));
  ASSERT_EQ(sent.size(), 1u);
  ASSERT_TRUE(sent.back().value("ok", false));
  EXPECT_TRUE(sent.back()["result"]["skip_frame_checksum"].get<bool>());
}

namespace {

fs::path RepoRootDir() {
  return fs::path(__FILE__).parent_path().parent_path();
}

void CopyProjectWithoutCookCache(const fs::path& src, const fs::path& dst) {
  fs::create_directories(dst);
  for (const auto& entry : fs::recursive_directory_iterator(src)) {
    const fs::path rel = fs::relative(entry.path(), src);
    if (!rel.empty()) {
      const std::string first = rel.begin()->string();
      if (first == ".mercury" || first == "build" || first == ".git") {
        continue;
      }
    }
    const fs::path target = dst / rel;
    if (entry.is_directory()) {
      fs::create_directories(target);
    } else if (entry.is_regular_file()) {
      fs::create_directories(target.parent_path());
      fs::copy_file(entry.path(), target, fs::copy_options::overwrite_existing);
    }
  }
}

std::vector<uint8_t> ReadFileBytes(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  if (!in.good()) return {};
  return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
}

struct ImageLumaStats {
  double mean_luma = 0.0;
  double luma_stddev = 0.0;
  double color_diff_mean = 0.0;  // mean(|R-G| + |G-B|)
  uint32_t non_black_pixels = 0;
  uint32_t total_pixels = 0;
};

ImageLumaStats AnalyzeRgbaImage(const uint8_t* rgba, int w, int h) {
  ImageLumaStats s;
  if (!rgba || w <= 0 || h <= 0) return s;
  s.total_pixels = static_cast<uint32_t>(w) * static_cast<uint32_t>(h);
  double sum = 0.0;
  double sum_sq = 0.0;
  double color_diff = 0.0;
  for (uint32_t i = 0; i < s.total_pixels; ++i) {
    const uint8_t r = rgba[i * 4u + 0u];
    const uint8_t g = rgba[i * 4u + 1u];
    const uint8_t b = rgba[i * 4u + 2u];
    const double y = 0.299 * r + 0.587 * g + 0.114 * b;
    sum += y;
    sum_sq += y * y;
    color_diff += std::abs(static_cast<int>(r) - static_cast<int>(g)) +
                  std::abs(static_cast<int>(g) - static_cast<int>(b));
    if (r > 8 || g > 8 || b > 8) ++s.non_black_pixels;
  }
  s.mean_luma = sum / static_cast<double>(s.total_pixels);
  const double var =
      std::max(0.0, (sum_sq / static_cast<double>(s.total_pixels)) -
                        s.mean_luma * s.mean_luma);
  s.luma_stddev = std::sqrt(var);
  s.color_diff_mean = color_diff / static_cast<double>(s.total_pixels);
  return s;
}

}  // namespace

TEST(RuntimeHostIpcTest, RendersCookedRollABallAndMonkeyBallNonBlackLit3D) {
  const fs::path repo = RepoRootDir();
  const fs::path roll_src = repo / "examples" / "roll_a_ball";
  const fs::path monkey_src = repo / "examples" / "monkey_ball";
  ASSERT_TRUE(fs::is_directory(roll_src)) << roll_src;
  ASSERT_TRUE(fs::is_directory(monkey_src)) << monkey_src;

  TempDir tmp;
  const fs::path roll_dir = tmp.path / "roll_a_ball";
  const fs::path monkey_dir = tmp.path / "monkey_ball";
  CopyProjectWithoutCookCache(roll_src, roll_dir);
  CopyProjectWithoutCookCache(monkey_src, monkey_dir);

  RealIpcHarness ipc;
  std::string err;
  ASSERT_TRUE(ipc.Start(err)) << err;

  json resp;
  std::vector<RealIpcHarness::ReceivedFrame> events;

  ASSERT_TRUE(ipc.Call("Handshake",
                       json{{"protocol_version", 1},
                            {"editor_pid", static_cast<uint32_t>(getpid())},
                            {"transport", "shm"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();

  // 1. Uncooked project SetProjectRoot MUST succeed (fallback in-memory
  // Project) so uncooked projects don't stay permanently disconnected while
  // background auto-cook runs!
  ASSERT_TRUE(ipc.Call(
      "SetProjectRoot",
      json{{"project_root", roll_dir.string()}, {"cooked_profile", "desktop"}},
      resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_TRUE(resp["result"]["has_mproj"].get<bool>());

  // 2. Cook roll_a_ball and verify real lit 3D scene pixels via
  // CaptureViewport!
  std::string cook_err;
  ASSERT_TRUE(Mercury::test::CookProject(roll_dir, &cook_err, true))
      << cook_err;

  ASSERT_TRUE(ipc.Call(
      "SetProjectRoot",
      json{{"project_root", roll_dir.string()}, {"cooked_profile", "desktop"}},
      resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();

  const auto roll_map_bytes =
      ReadFileBytes(roll_dir / ".mercury" / "cooked" / "desktop" / "Content" /
                    "Maps" / "main.mmap.mbin");
  ASSERT_FALSE(roll_map_bytes.empty());

  ASSERT_TRUE(ipc.Call("LoadCookedMap",
                       json{{"flatbuf_bytes", MakeBinary(roll_map_bytes)},
                            {"map_path", "res://Content/Maps/main.mmap"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_GT(resp["result"]["node_count"].get<uint64_t>(), 5u);

  ASSERT_TRUE(
      ipc.Call("CaptureViewport",
               json{{"width", 320},
                    {"height", 180},
                    {"format", "png"},
                    {"camera_override",
                     json{{"position", json::array({0.0f, 10.0f, 12.0f})},
                          {"target", json::array({0.0f, 0.0f, 0.0f})},
                          {"fov", 60.0f},
                          {"render_mode", "lit"},
                          {"lighting_enabled", true},
                          {"skybox_enabled", true}}}},
               resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  {
    const std::string backend = resp["result"].value("backend", "");
    std::vector<uint8_t> png_bytes;
    ASSERT_TRUE(ExtractBinary(resp["result"]["png_bytes"], png_bytes));
    int w = 0, h = 0, c = 0;
    stbi_uc* rgba = stbi_load_from_memory(
        png_bytes.data(), static_cast<int>(png_bytes.size()), &w, &h, &c, 4);
    ASSERT_NE(rgba, nullptr);
    const ImageLumaStats stats = AnalyzeRgbaImage(rgba, w, h);
    stbi_image_free(rgba);
    std::printf(
        "[roll_a_ball CaptureViewport] backend=%s mean_luma=%.1f "
        "luma_stddev=%.1f color_diff=%.1f non_black=%u/%u\n",
        backend.c_str(), stats.mean_luma, stats.luma_stddev,
        stats.color_diff_mean, stats.non_black_pixels, stats.total_pixels);
    EXPECT_EQ(backend, "bgfx");
    EXPECT_GT(stats.mean_luma, 25.0);
    EXPECT_GT(stats.luma_stddev, 10.0);
    EXPECT_GT(stats.non_black_pixels, stats.total_pixels / 2u);
  }

  // 3. Cook monkey_ball (includes equirect skybox + track + obstacles + ball)
  //    and verify real lit 3D geometry + skybox pixels via CaptureViewport!
  ASSERT_TRUE(Mercury::test::CookProject(monkey_dir, &cook_err, true))
      << cook_err;

  ASSERT_TRUE(ipc.Call("SetProjectRoot",
                       json{{"project_root", monkey_dir.string()},
                            {"cooked_profile", "desktop"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();

  const auto monkey_map_bytes =
      ReadFileBytes(monkey_dir / ".mercury" / "cooked" / "desktop" / "Content" /
                    "Maps" / "main.mmap.mbin");
  ASSERT_FALSE(monkey_map_bytes.empty());

  ASSERT_TRUE(ipc.Call("LoadCookedMap",
                       json{{"flatbuf_bytes", MakeBinary(monkey_map_bytes)},
                            {"map_path", "res://Content/Maps/main.mmap"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_GT(resp["result"]["node_count"].get<uint64_t>(), 5u);

  ASSERT_TRUE(ipc.Call("CaptureViewport",
                       json{{"width", 320},
                            {"height", 180},
                            {"format", "png"},
                            {"camera_override",
                             json{{"position", json::array({0.0f, 5.5f, 9.0f})},
                                  {"target", json::array({0.0f, 0.5f, -4.0f})},
                                  {"fov", 60.0f},
                                  {"render_mode", "lit"},
                                  {"lighting_enabled", true},
                                  {"skybox_enabled", true}}}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  {
    const std::string backend = resp["result"].value("backend", "");
    std::vector<uint8_t> png_bytes;
    ASSERT_TRUE(ExtractBinary(resp["result"]["png_bytes"], png_bytes));
    int w = 0, h = 0, c = 0;
    stbi_uc* rgba = stbi_load_from_memory(
        png_bytes.data(), static_cast<int>(png_bytes.size()), &w, &h, &c, 4);
    ASSERT_NE(rgba, nullptr);
    const ImageLumaStats stats = AnalyzeRgbaImage(rgba, w, h);
    stbi_image_free(rgba);
    std::printf(
        "[monkey_ball CaptureViewport] backend=%s mean_luma=%.1f "
        "luma_stddev=%.1f color_diff=%.1f non_black=%u/%u\n",
        backend.c_str(), stats.mean_luma, stats.luma_stddev,
        stats.color_diff_mean, stats.non_black_pixels, stats.total_pixels);
    EXPECT_EQ(backend, "bgfx");
    EXPECT_GT(stats.mean_luma, 25.0);
    EXPECT_GT(stats.luma_stddev, 10.0);
    EXPECT_GT(stats.color_diff_mean, 5.0);
    EXPECT_GT(stats.non_black_pixels, stats.total_pixels / 2u);
  }

  ASSERT_TRUE(ipc.Call("Shutdown", json::object(), resp, events));
  ASSERT_TRUE(resp.value("ok", false));
  CloseEventFds(events);
}

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
TEST(RuntimeHostMacosZeroCopyTest,
     IosurfaceRendersNonBlack3DAndSustainsOver120Fps) {
  const fs::path roll_src = RepoRootDir() / "examples" / "roll_a_ball";
  ASSERT_TRUE(fs::is_directory(roll_src));

  TempDir tmp;
  const fs::path roll_dir = tmp.path / "roll_a_ball";
  CopyProjectWithoutCookCache(roll_src, roll_dir);

  std::string cook_err;
  ASSERT_TRUE(Mercury::test::CookProject(roll_dir, &cook_err, true))
      << cook_err;

  HostRenderer renderer;
  std::string proj_name;
  bool has_mproj = false;
  std::string err;
  ASSERT_TRUE(renderer.Scene().SetProjectRoot(roll_dir.string(), "desktop",
                                              proj_name, has_mproj, err))
      << err;
  ASSERT_TRUE(has_mproj);

  const auto map_bytes =
      ReadFileBytes(roll_dir / ".mercury" / "cooked" / "desktop" / "Content" /
                    "Maps" / "main.mmap.mbin");
  ASSERT_FALSE(map_bytes.empty());

  uint64_t node_count = 0;
  uint64_t root_uid = 0;
  ASSERT_TRUE(renderer.Scene().LoadCookedMap(
      map_bytes, "res://Content/Maps/main.mmap", node_count, root_uid, err))
      << err;
  ASSERT_GT(node_count, 5u);

  // Bind bgfx's shared MetalViewportSurface at 1280x720 (zero staging texture).
  std::shared_ptr<Mercury::gfx::MetalViewportSurface> surface;
  ASSERT_TRUE(renderer.ResizeMainViewportMacOS(1280, 720, surface, err)) << err;
  ASSERT_NE(surface, nullptr);
  EXPECT_EQ(surface->Width(), 1280u);
  EXPECT_EQ(surface->Height(), 720u);

  ViewportCameraState cam;
  cam.target = glm::vec3(0.0f, 0.0f, 0.0f);
  cam.distance = 16.0f;
  cam.pitch = -35.0f;
  cam.yaw = 25.0f;
  cam.fov = 60.0f;
  cam.render_mode = "lit";
  cam.lighting_enabled = true;
  cam.skybox_enabled = true;
  renderer.Scene().SetMainCamera(cam);

  // Warmup shader pipelines & Metal caches.
  int last_slot = -1;
  uint64_t last_fid = 0;
  std::string backend;
  for (int i = 0; i < 6; ++i) {
    ASSERT_TRUE(
        renderer.RenderMainViewportMacOS(last_slot, last_fid, backend, err))
        << err;
    EXPECT_EQ(backend, "bgfx_metal_iosurface");
    EXPECT_GE(last_slot, 0);
    EXPECT_LT(last_slot, 3);
  }
  EXPECT_EQ(renderer.CpuReadbackFrames(), 0u);

  // Benchmark 120 interactive orbiting frames at 1280x720 with ZERO CPU
  // readback.
  constexpr int kBenchFrames = 120;
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kBenchFrames; ++i) {
    cam.yaw = 25.0f + static_cast<float>(i) * 1.5f;
    renderer.Scene().SetMainCamera(cam);
    ASSERT_TRUE(
        renderer.RenderMainViewportMacOS(last_slot, last_fid, backend, err))
        << err;
  }
  const auto t1 = std::chrono::steady_clock::now();
  const double elapsed_sec = std::chrono::duration<double>(t1 - t0).count();
  const double fps = static_cast<double>(kBenchFrames) / elapsed_sec;
  const double ms_per_frame = (elapsed_sec * 1000.0) / kBenchFrames;

  std::printf(
      "[macOS Zero-Copy Metal IOSurface Benchmark 1280x720] %d frames in %.3f "
      "s "
      "=> %.1f FPS (%.2f ms/frame), cpu_readbacks=%llu, "
      "zero_copy_frames=%llu\n",
      kBenchFrames, elapsed_sec, fps, ms_per_frame,
      static_cast<unsigned long long>(renderer.CpuReadbackFrames()),
      static_cast<unsigned long long>(renderer.ZeroCopyMacosFrames()));

  EXPECT_EQ(renderer.CpuReadbackFrames(), 0u);
  EXPECT_GE(renderer.ZeroCopyMacosFrames(),
            static_cast<uint64_t>(kBenchFrames + 6));
  EXPECT_GT(fps, 120.0)
      << "Zero-copy macOS Metal IOSurface rendering must sustain >120fps";

  // Inspect actual NV12 pixels written by the GPU Metal compute shader into the
  // IOSurface slot (verifies real lit 3D scene geometry, NOT black/empty!).
  auto verify_iosurface_non_black = [&](int slot, const char* label) {
    void* pb_raw = surface->AcquireSlot(slot);
    ASSERT_NE(pb_raw, nullptr);
    CVPixelBufferRef pb = static_cast<CVPixelBufferRef>(pb_raw);
    IOSurfaceRef iosurf = CVPixelBufferGetIOSurface(pb);
    ASSERT_NE(iosurf, nullptr);
    ASSERT_EQ(IOSurfaceLock(iosurf, kIOSurfaceLockReadOnly, nullptr),
              kIOReturnSuccess);

    const size_t yw = IOSurfaceGetWidthOfPlane(iosurf, 0);
    const size_t yh = IOSurfaceGetHeightOfPlane(iosurf, 0);
    const size_t ybpr = IOSurfaceGetBytesPerRowOfPlane(iosurf, 0);
    const uint8_t* ybase =
        static_cast<const uint8_t*>(IOSurfaceGetBaseAddressOfPlane(iosurf, 0));
    ASSERT_NE(ybase, nullptr);

    double y_sum = 0.0;
    double y_sum_sq = 0.0;
    size_t non_black = 0;
    const size_t total = yw * yh;
    for (size_t row = 0; row < yh; ++row) {
      const uint8_t* p = ybase + row * ybpr;
      for (size_t x = 0; x < yw; ++x) {
        const double v = static_cast<double>(p[x]);
        y_sum += v;
        y_sum_sq += v * v;
        if (p[x] > 12) ++non_black;
      }
    }
    const double mean_y = y_sum / static_cast<double>(total);
    const double std_y = std::sqrt(
        std::max(0.0, y_sum_sq / static_cast<double>(total) - mean_y * mean_y));

    const size_t uvw = IOSurfaceGetWidthOfPlane(iosurf, 1);
    const size_t uvh = IOSurfaceGetHeightOfPlane(iosurf, 1);
    const size_t uvbpr = IOSurfaceGetBytesPerRowOfPlane(iosurf, 1);
    const uint8_t* uvbase =
        static_cast<const uint8_t*>(IOSurfaceGetBaseAddressOfPlane(iosurf, 1));
    ASSERT_NE(uvbase, nullptr);
    int max_chroma_dev = 0;
    for (size_t row = 0; row < uvh; ++row) {
      const uint8_t* p = uvbase + row * uvbpr;
      for (size_t x = 0; x < uvw * 2u; ++x) {
        max_chroma_dev =
            std::max(max_chroma_dev, std::abs(static_cast<int>(p[x]) - 128));
      }
    }

    IOSurfaceUnlock(iosurf, kIOSurfaceLockReadOnly, nullptr);
    CFRelease(pb);

    std::printf(
        "[%s NV12 IOSurface slot=%d] mean_Y=%.1f stddev_Y=%.1f "
        "max_chroma_dev=%d non_black=%zu/%zu\n",
        label, slot, mean_y, std_y, max_chroma_dev, non_black, total);
    EXPECT_GT(mean_y, 25.0);
    EXPECT_GT(std_y, 10.0);
    EXPECT_GT(max_chroma_dev, 12);
    EXPECT_GT(non_black, total / 2u);
  };

  verify_iosurface_non_black(last_slot, "before_capture");

  // Taking an arbitrary-size PNG CaptureViewport MUST NOT clobber or invalidate
  // the live macOS IOSurface ring!
  std::vector<uint8_t> cap_rgba;
  std::string cap_backend;
  ASSERT_TRUE(renderer.RenderMainViewport(320, 180, cap_rgba, cap_backend, err))
      << err;
  EXPECT_EQ(cap_backend, "bgfx");
  const ImageLumaStats cap_stats = AnalyzeRgbaImage(cap_rgba.data(), 320, 180);
  EXPECT_GT(cap_stats.mean_luma, 25.0);
  EXPECT_GT(cap_stats.luma_stddev, 10.0);

  // Subsequent live zero-copy frame must still render cleanly into the 1280x720
  // IOSurface ring!
  EXPECT_EQ(surface->Width(), 1280u);
  EXPECT_EQ(surface->Height(), 720u);
  ASSERT_TRUE(
      renderer.RenderMainViewportMacOS(last_slot, last_fid, backend, err))
      << err;
  verify_iosurface_non_black(last_slot, "after_capture");
}
#endif

TEST(RuntimeHostIpcTest, UncookedModelDoesNotPoisonCacheAfterCookReload) {
  TempDir tmp;
  auto proj = Project::Create(tmp.path / "model_proj.mproj", "ModelProj");
  ASSERT_TRUE(proj->Save());

  // Write a simple raw OBJ cube (3x3x3 centered at origin) into models/box.obj.
  const fs::path obj_path = tmp.path / "models" / "box.obj";
  fs::create_directories(obj_path.parent_path());
  {
    std::ofstream of(obj_path);
    of << "v -1.5 -1.5 -1.5\n"
       << "v  1.5 -1.5 -1.5\n"
       << "v  1.5  1.5 -1.5\n"
       << "v -1.5  1.5 -1.5\n"
       << "v -1.5 -1.5  1.5\n"
       << "v  1.5 -1.5  1.5\n"
       << "v  1.5  1.5  1.5\n"
       << "v -1.5  1.5  1.5\n"
       << "f 1 3 2\nf 1 4 3\n"
       << "f 5 6 7\nf 5 7 8\n"
       << "f 1 2 6\nf 1 6 5\n"
       << "f 2 3 7\nf 2 7 6\n"
       << "f 3 4 8\nf 3 8 7\n"
       << "f 4 1 5\nf 4 5 8\n";
  }

  // Build a CookedMap referencing res://models/box.obj with a DirectionalLight.
  flatbuffers::FlatBufferBuilder fbb(1024);
  mtext::PropertyList tr_props;
  tr_props.Set("position", glm::vec3(0.0f, 0.0f, 0.0f));
  tr_props.Set("rotation", glm::vec3(0.0f, 0.0f, 0.0f));
  tr_props.Set("scale", glm::vec3(1.0f, 1.0f, 1.0f));

  mtext::PropertyList mr_props;
  mr_props.Set("mesh", std::string("model"));
  mr_props.Set("model", mtext::Resource{"res://models/box.obj"});
  mr_props.Set("color", mtext::Color{glm::vec4(0.95f, 0.45f, 0.15f, 1.0f)});
  mr_props.Set("visible", true);

  std::vector<flatbuffers::Offset<Fbs::CookedComponent>> model_comps;
  model_comps.push_back(Fbs::CreateCookedComponent(
      fbb, fbb.CreateString("Transform"), cooked::Fnv1a64("Transform"),
      cooked::PropertyListToFbs(fbb, tr_props)));
  model_comps.push_back(Fbs::CreateCookedComponent(
      fbb, fbb.CreateString("MeshRenderer"), cooked::Fnv1a64("MeshRenderer"),
      cooked::PropertyListToFbs(fbb, mr_props)));

  mtext::PropertyList sun_tr;
  sun_tr.Set("position", glm::vec3(0.0f, 8.0f, 0.0f));
  sun_tr.Set("rotation", glm::vec3(-45.0f, -30.0f, 0.0f));
  mtext::PropertyList sun_light;
  sun_light.Set("intensity", 1.5);
  sun_light.Set("ambient", mtext::Color{glm::vec4(0.35f, 0.38f, 0.45f, 1.0f)});
  std::vector<flatbuffers::Offset<Fbs::CookedComponent>> sun_comps;
  sun_comps.push_back(Fbs::CreateCookedComponent(
      fbb, fbb.CreateString("Transform"), cooked::Fnv1a64("Transform"),
      cooked::PropertyListToFbs(fbb, sun_tr)));
  sun_comps.push_back(
      Fbs::CreateCookedComponent(fbb, fbb.CreateString("DirectionalLight"),
                                 cooked::Fnv1a64("DirectionalLight"),
                                 cooked::PropertyListToFbs(fbb, sun_light)));

  const uint64_t kRootUid = 1;
  const uint64_t kModelUid = 2;
  const uint64_t kSunUid = 3;
  std::vector<flatbuffers::Offset<Fbs::CookedNode>> nodes;
  nodes.push_back(Fbs::CreateCookedNodeDirect(fbb, -1, kRootUid, "World", "", 0,
                                              true, nullptr, 0, false));
  nodes.push_back(
      Fbs::CreateCookedNode(fbb, 0, kModelUid, fbb.CreateString("HeroModel"),
                            fbb.CreateString("Default"), 0, true,
                            fbb.CreateVector(model_comps), 0, false));
  nodes.push_back(Fbs::CreateCookedNode(
      fbb, 0, kSunUid, fbb.CreateString("Sun"), fbb.CreateString("Default"), 0,
      true, fbb.CreateVector(sun_comps), 0, false));

  auto root =
      Fbs::CreateCookedMapDirect(fbb, 2, "1.0.0", false, &nodes, nullptr);
  Fbs::FinishCookedMapBuffer(fbb, root);
  std::vector<uint8_t> map_bytes(fbb.GetBufferPointer(),
                                 fbb.GetBufferPointer() + fbb.GetSize());

  RealIpcHarness ipc;
  std::string err;
  ASSERT_TRUE(ipc.Start(err)) << err;
  json resp;
  std::vector<RealIpcHarness::ReceivedFrame> events;

  ASSERT_TRUE(ipc.Call("Handshake",
                       json{{"protocol_version", 1},
                            {"editor_pid", static_cast<uint32_t>(getpid())},
                            {"transport", "shm"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false));

  // Open BEFORE cooking: SetProjectRoot and LoadCookedMap both succeed; model
  // isn't cooked yet so bounds are invalid, but nullptr MUST NOT be cached!
  ASSERT_TRUE(ipc.Call(
      "SetProjectRoot",
      json{{"project_root", tmp.path.string()}, {"cooked_profile", "desktop"}},
      resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();

  ASSERT_TRUE(ipc.Call("LoadCookedMap",
                       json{{"flatbuf_bytes", MakeBinary(map_bytes)},
                            {"map_path", "res://world.mmap"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();

  // Now run mercury-cook (simulating background auto-cook completing).
  std::string cook_err;
  ASSERT_TRUE(Mercury::test::CookProject(tmp.path, &cook_err, true))
      << cook_err;

  // Reload the map (without even needing SetProjectRoot again!) -> model loads!
  ASSERT_TRUE(ipc.Call("LoadCookedMap",
                       json{{"flatbuf_bytes", MakeBinary(map_bytes)},
                            {"map_path", "res://world.mmap"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();

  ASSERT_TRUE(ipc.Call("GetNodeBounds",
                       json{{"uids", json::array({kModelUid})}}, resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  ASSERT_EQ(resp["result"]["bounds"].size(), 1u);
  EXPECT_TRUE(resp["result"]["bounds"][0]["valid"].get<bool>());
  EXPECT_NEAR(resp["result"]["bounds"][0]["min"][0].get<float>(), -1.5f, 0.05f);
  EXPECT_NEAR(resp["result"]["bounds"][0]["max"][0].get<float>(), 1.5f, 0.05f);

  // CaptureViewport must show the lit orange 3D model!
  ASSERT_TRUE(ipc.Call("CaptureViewport",
                       json{{"width", 256},
                            {"height", 144},
                            {"format", "png"},
                            {"camera_override",
                             json{{"position", json::array({4.0f, 3.0f, 5.0f})},
                                  {"target", json::array({0.0f, 0.0f, 0.0f})},
                                  {"fov", 55.0f},
                                  {"render_mode", "lit"},
                                  {"lighting_enabled", true}}}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  std::vector<uint8_t> png_bytes;
  ASSERT_TRUE(ExtractBinary(resp["result"]["png_bytes"], png_bytes));
  int w = 0, h = 0, c = 0;
  stbi_uc* rgba = stbi_load_from_memory(
      png_bytes.data(), static_cast<int>(png_bytes.size()), &w, &h, &c, 4);
  ASSERT_NE(rgba, nullptr);
  const ImageLumaStats stats = AnalyzeRgbaImage(rgba, w, h);
  stbi_image_free(rgba);
  std::printf(
      "[Uncooked->Cooked OBJ model CaptureViewport] mean_luma=%.1f "
      "luma_stddev=%.1f color_diff=%.1f\n",
      stats.mean_luma, stats.luma_stddev, stats.color_diff_mean);
  EXPECT_GT(stats.mean_luma, 25.0);
  EXPECT_GT(stats.luma_stddev, 15.0);
  EXPECT_GT(stats.color_diff_mean, 10.0);

  ASSERT_TRUE(ipc.Call("Shutdown", json::object(), resp, events));
  ASSERT_TRUE(resp.value("ok", false));
  CloseEventFds(events);
}

TEST(RuntimeHostIpcTest, ExternalTexturesLoadAndRenderAfterUncookedAutoCook) {
  TempDir tmp;
  std::filesystem::create_directories(tmp.path / "textures");
  std::filesystem::create_directories(tmp.path / "Content" / "Textures");
  std::filesystem::create_directories(tmp.path / "Content" / "Assets");
  std::filesystem::create_directories(tmp.path / "models");
  std::filesystem::create_directories(tmp.path / "private" / "huge_pack");
  std::filesystem::create_directories(tmp.path / "Builds" / "app");

  {
    std::ofstream f(tmp.path / "tex_test.mproj");
    f << "[project]\nformat = 2\n[project.props]\nname = \"TexTest\"\n";
  }
  {
    // Gitignore private/ (simulating WrenchingSpace's 91k-file raw asset
    // folder)
    std::ofstream f(tmp.path / ".gitignore");
    f << ".mercury/\nprivate/\nBuilds/\n";
  }
  {
    // Put intentionally corrupt PNGs in ignored dirs to prove mercury-cook
    // skips them and never stalls or fails before reaching textures/.
    std::ofstream f1(tmp.path / "private" / "huge_pack" / "corrupt.png",
                     std::ios::binary);
    f1 << "not a valid png";
    std::ofstream f2(tmp.path / "Builds" / "app" / "junk.png",
                     std::ios::binary);
    f2 << "not a valid png";
  }

  auto write_solid_png = [](const std::filesystem::path& p, uint8_t r,
                            uint8_t g, uint8_t b) {
    constexpr int kW = 16;
    constexpr int kH = 16;
    std::vector<uint8_t> rgba(kW * kH * 4);
    for (int i = 0; i < kW * kH; ++i) {
      rgba[i * 4 + 0] = r;
      rgba[i * 4 + 1] = g;
      rgba[i * 4 + 2] = b;
      rgba[i * 4 + 3] = 255;
    }
    ASSERT_NE(
        stbi_write_png(p.string().c_str(), kW, kH, 4, rgba.data(), kW * 4), 0)
        << "failed to write " << p;
  };

  // Vivid external PNG textures in BOTH root `textures/` and
  // `Content/Textures/`.
  write_solid_png(tmp.path / "textures" / "vivid_green.png", 15, 240, 20);
  write_solid_png(tmp.path / "Content" / "Textures" / "vivid_blue.png", 20, 35,
                  245);
  write_solid_png(tmp.path / "textures" / "vivid_red.png", 245, 20, 15);

  // Materials with pure white tint so rendered color MUST come from textures.
  {
    std::ofstream f(tmp.path / "Content" / "Assets" / "mat_green.masset");
    f << "[masset]\nformat = 2\ntype = \"Material\"\n[masset.props]\n"
      << "color = { color = [1.0, 1.0, 1.0, 1.0] }\n"
      << "roughness = 0.7\n"
      << "unlit = true\n"
      << "texture = { res = \"res://textures/vivid_green.png\" }\n";
  }
  {
    std::ofstream f(tmp.path / "Content" / "Assets" / "mat_blue.masset");
    f << "[masset]\nformat = 2\ntype = \"Material\"\n[masset.props]\n"
      << "color = { color = [1.0, 1.0, 1.0, 1.0] }\n"
      << "roughness = 0.7\n"
      << "unlit = true\n"
      << "texture = { res = \"res://Content/Textures/vivid_blue.png\" }\n";
  }

  // OBJ model referencing external texture ../textures/vivid_red.png.
  {
    std::ofstream f(tmp.path / "models" / "red_box.mtl");
    f << "newmtl RedMat\nKd 1.0 1.0 1.0\nmap_Kd ../textures/vivid_red.png\n";
  }
  {
    std::ofstream f(tmp.path / "models" / "red_box.obj");
    f << "mtllib red_box.mtl\nusemtl RedMat\n"
      << "v -1.0 -1.0  1.0\nv  1.0 -1.0  1.0\nv  1.0  1.0  1.0\nv -1.0  1.0  "
         "1.0\n"
      << "v -1.0 -1.0 -1.0\nv  1.0 -1.0 -1.0\nv  1.0  1.0 -1.0\nv -1.0  1.0 "
         "-1.0\n"
      << "vt 0.0 0.0\nvt 1.0 0.0\nvt 1.0 1.0\nvt 0.0 1.0\n"
      << "f 1/1 2/2 3/3\nf 1/1 3/3 4/4\n"
      << "f 6/1 5/2 8/3\nf 6/1 8/3 7/4\n"
      << "f 2/1 6/2 7/3\nf 2/1 7/3 3/4\n"
      << "f 5/1 1/2 4/3\nf 5/1 4/3 8/4\n"
      << "f 4/1 3/2 7/3\nf 4/1 7/3 8/4\n"
      << "f 5/1 6/2 2/3\nf 5/1 2/3 1/4\n";
  }

  // Build CookedMap with 3 side-by-side objects:
  //   Left  (x=-3): cube with mat_green (res://textures/vivid_green.png)
  //   Mid   (x= 0): cube with mat_blue  (res://Content/Textures/vivid_blue.png)
  //   Right (x=+3): OBJ model with external texture ../textures/vivid_red.png
  flatbuffers::FlatBufferBuilder fbb(2048);
  auto make_cube_node = [&](uint64_t uid, const char* name, float x,
                            const char* mat_res) {
    mtext::PropertyList tr_props;
    tr_props.Set("position", glm::vec3(x, 0.0f, 0.0f));
    tr_props.Set("scale", glm::vec3(2.0f, 2.0f, 2.0f));
    mtext::PropertyList mr_props;
    mr_props.Set("mesh", std::string("cube"));
    mr_props.Set("material", mtext::Resource{mat_res});
    mr_props.Set("visible", true);
    std::vector<flatbuffers::Offset<Fbs::CookedComponent>> comps;
    comps.push_back(Fbs::CreateCookedComponent(
        fbb, fbb.CreateString("Transform"), cooked::Fnv1a64("Transform"),
        cooked::PropertyListToFbs(fbb, tr_props)));
    comps.push_back(Fbs::CreateCookedComponent(
        fbb, fbb.CreateString("MeshRenderer"), cooked::Fnv1a64("MeshRenderer"),
        cooked::PropertyListToFbs(fbb, mr_props)));
    return Fbs::CreateCookedNode(fbb, 0, uid, fbb.CreateString(name),
                                 fbb.CreateString("Default"), 0, true,
                                 fbb.CreateVector(comps), 0, false);
  };

  mtext::PropertyList model_tr;
  model_tr.Set("position", glm::vec3(3.0f, 0.0f, 0.0f));
  mtext::PropertyList model_mr;
  model_mr.Set("mesh", std::string("model"));
  model_mr.Set("model", mtext::Resource{"res://models/red_box.obj"});
  model_mr.Set("visible", true);
  std::vector<flatbuffers::Offset<Fbs::CookedComponent>> model_comps;
  model_comps.push_back(Fbs::CreateCookedComponent(
      fbb, fbb.CreateString("Transform"), cooked::Fnv1a64("Transform"),
      cooked::PropertyListToFbs(fbb, model_tr)));
  model_comps.push_back(Fbs::CreateCookedComponent(
      fbb, fbb.CreateString("MeshRenderer"), cooked::Fnv1a64("MeshRenderer"),
      cooked::PropertyListToFbs(fbb, model_mr)));

  mtext::PropertyList sun_tr;
  sun_tr.Set("position", glm::vec3(0.0f, 8.0f, 8.0f));
  sun_tr.Set("rotation", glm::vec3(-35.0f, 0.0f, 0.0f));
  mtext::PropertyList sun_light;
  sun_light.Set("intensity", 2.0);
  sun_light.Set("ambient", mtext::Color{glm::vec4(0.8f, 0.8f, 0.8f, 1.0f)});
  std::vector<flatbuffers::Offset<Fbs::CookedComponent>> sun_comps;
  sun_comps.push_back(Fbs::CreateCookedComponent(
      fbb, fbb.CreateString("Transform"), cooked::Fnv1a64("Transform"),
      cooked::PropertyListToFbs(fbb, sun_tr)));
  sun_comps.push_back(
      Fbs::CreateCookedComponent(fbb, fbb.CreateString("DirectionalLight"),
                                 cooked::Fnv1a64("DirectionalLight"),
                                 cooked::PropertyListToFbs(fbb, sun_light)));

  std::vector<flatbuffers::Offset<Fbs::CookedNode>> nodes;
  nodes.push_back(Fbs::CreateCookedNodeDirect(fbb, -1, 1, "World", "", 0, true,
                                              nullptr, 0, false));
  nodes.push_back(make_cube_node(2, "GreenCube", -3.0f,
                                 "res://Content/Assets/mat_green.masset"));
  nodes.push_back(make_cube_node(3, "BlueCube", 0.0f,
                                 "res://Content/Assets/mat_blue.masset"));
  nodes.push_back(Fbs::CreateCookedNode(
      fbb, 0, 4, fbb.CreateString("RedModel"), fbb.CreateString("Default"), 0,
      true, fbb.CreateVector(model_comps), 0, false));
  nodes.push_back(Fbs::CreateCookedNode(fbb, 0, 5, fbb.CreateString("Sun"),
                                        fbb.CreateString("Default"), 0, true,
                                        fbb.CreateVector(sun_comps), 0, false));

  auto root =
      Fbs::CreateCookedMapDirect(fbb, 2, "1.0.0", false, &nodes, nullptr);
  Fbs::FinishCookedMapBuffer(fbb, root);
  std::vector<uint8_t> map_bytes(fbb.GetBufferPointer(),
                                 fbb.GetBufferPointer() + fbb.GetSize());

  RealIpcHarness ipc;
  std::string err;
  ASSERT_TRUE(ipc.Start(err)) << err;
  json resp;
  std::vector<RealIpcHarness::ReceivedFrame> events;

  ASSERT_TRUE(ipc.Call("Handshake",
                       json{{"protocol_version", 1},
                            {"editor_pid", static_cast<uint32_t>(getpid())},
                            {"transport", "shm"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false));

  // 1. Open UNCOOKED project first (simulating editor opening before
  // auto-cook).
  ASSERT_TRUE(ipc.Call(
      "SetProjectRoot",
      json{{"project_root", tmp.path.string()}, {"cooked_profile", "desktop"}},
      resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  ASSERT_TRUE(ipc.Call("LoadCookedMap",
                       json{{"flatbuf_bytes", MakeBinary(map_bytes)},
                            {"map_path", "res://world.mmap"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();

  auto capture_pixels = [&](std::vector<uint8_t>& out_rgba, int& out_w,
                            int& out_h) {
    ASSERT_TRUE(ipc.Call(
        "CaptureViewport",
        json{{"width", 300},
             {"height", 120},
             {"format", "png"},
             {"camera_override",
              json{{"position", json::array({0.0f, 0.0f, 8.5f})},
                   {"target", json::array({0.0f, 0.0f, 0.0f})},
                   {"fov", 45.0f},
                   {"render_mode", "lit"},
                   {"lighting_enabled", true},
                   {"skybox_enabled", false},
                   {"background", json::array({0.05f, 0.05f, 0.05f, 1.0f})}}}},
        resp, events));
    ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
    std::vector<uint8_t> png_bytes;
    ASSERT_TRUE(ExtractBinary(resp["result"]["png_bytes"], png_bytes));
    int c = 0;
    stbi_uc* px = stbi_load_from_memory(png_bytes.data(),
                                        static_cast<int>(png_bytes.size()),
                                        &out_w, &out_h, &c, 4);
    ASSERT_NE(px, nullptr);
    out_rgba.assign(px, px + static_cast<size_t>(out_w) * out_h * 4);
    stbi_image_free(px);
  };

  // Capture before cooking: scene renders, external textures not yet cooked.
  std::vector<uint8_t> pre_rgba;
  int pre_w = 0, pre_h = 0;
  capture_pixels(pre_rgba, pre_w, pre_h);

  // 2. Run mercury-cook (must skip private/ & Builds/ and cook textures/ +
  // Content/Textures/).
  std::string cook_err;
  ASSERT_TRUE(Mercury::test::CookProject(tmp.path, &cook_err, true))
      << cook_err;
  EXPECT_TRUE(std::filesystem::is_regular_file(
      tmp.path / ".mercury/cooked/desktop/textures/vivid_green.png.ktx2"));
  EXPECT_TRUE(std::filesystem::is_regular_file(
      tmp.path /
      ".mercury/cooked/desktop/Content/Textures/vivid_blue.png.ktx2"));
  EXPECT_TRUE(std::filesystem::is_regular_file(
      tmp.path / ".mercury/cooked/desktop/textures/vivid_red.png.ktx2"));
  EXPECT_FALSE(
      std::filesystem::exists(tmp.path / ".mercury/cooked/desktop/private"));
  EXPECT_FALSE(
      std::filesystem::exists(tmp.path / ".mercury/cooked/desktop/Builds"));

  // 3. Re-apply SetProjectRoot + LoadCookedMap (exact editor post-cook
  // refresh).
  ASSERT_TRUE(ipc.Call(
      "SetProjectRoot",
      json{{"project_root", tmp.path.string()}, {"cooked_profile", "desktop"}},
      resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  ASSERT_TRUE(ipc.Call("LoadCookedMap",
                       json{{"flatbuf_bytes", MakeBinary(map_bytes)},
                            {"map_path", "res://world.mmap"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();

  std::vector<uint8_t> post_rgba;
  int w = 0, h = 0;
  capture_pixels(post_rgba, w, h);

  int green_pixels = 0;
  int blue_pixels = 0;
  int red_pixels = 0;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const size_t i = (static_cast<size_t>(y) * w + x) * 4;
      const int r = post_rgba[i + 0];
      const int g = post_rgba[i + 1];
      const int b = post_rgba[i + 2];
      if (g > r + 45 && g > b + 45) ++green_pixels;
      if (b > r + 45 && b > g + 45) ++blue_pixels;
      if (r > g + 45 && r > b + 45) ++red_pixels;
    }
  }
  std::printf(
      "[ExternalTextures E2E] green_px=%d blue_px=%d red_px=%d (image %dx%d)\n",
      green_pixels, blue_pixels, red_pixels, w, h);
  EXPECT_GT(green_pixels, 150)
      << "External texture res://textures/vivid_green.png did not appear!";
  EXPECT_GT(blue_pixels, 150)
      << "External texture res://Content/Textures/vivid_blue.png did not "
         "appear!";
  EXPECT_GT(red_pixels, 150)
      << "External OBJ texture ../textures/vivid_red.png did not appear!";

  // 4. Verify ReloadCookedAsset hot-swaps an external texture into live meshes!
  std::vector<uint8_t> green_ktx2;
  {
    std::ifstream kf(
        tmp.path / ".mercury/cooked/desktop/textures/vivid_green.png.ktx2",
        std::ios::binary);
    ASSERT_TRUE(kf.good());
    green_ktx2.assign(std::istreambuf_iterator<char>(kf),
                      std::istreambuf_iterator<char>());
  }
  ASSERT_FALSE(green_ktx2.empty());
  // Swap blue texture with green KTX2 via ReloadCookedAsset:
  ASSERT_TRUE(
      ipc.Call("ReloadCookedAsset",
               json{{"res_path", "res://Content/Textures/vivid_blue.png"},
                    {"data", MakeBinary(green_ktx2)}},
               resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_EQ(resp["result"]["kind"], "TextureKtx2");
  EXPECT_GE(resp["result"]["reloaded_count"].get<uint64_t>(), 1u);

  std::vector<uint8_t> swapped_rgba;
  capture_pixels(swapped_rgba, w, h);
  int swapped_green = 0;
  int swapped_blue = 0;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      const size_t i = (static_cast<size_t>(y) * w + x) * 4;
      const int r = swapped_rgba[i + 0];
      const int g = swapped_rgba[i + 1];
      const int b = swapped_rgba[i + 2];
      if (g > r + 45 && g > b + 45) ++swapped_green;
      if (b > r + 45 && b > g + 45) ++swapped_blue;
    }
  }
  EXPECT_GT(swapped_green, green_pixels + 100);
  EXPECT_LT(swapped_blue, 20);

  ASSERT_TRUE(ipc.Call("Shutdown", json::object(), resp, events));
  ASSERT_TRUE(resp.value("ok", false));
  CloseEventFds(events);
}

#endif  // !defined(_WIN32)

}  // namespace
}  // namespace Mercury::runtime_host
