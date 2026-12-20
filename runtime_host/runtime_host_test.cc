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
  nodes.push_back(Fbs::CreateCookedNode(
      fbb, 0, cube_uid, fbb.CreateString("HeroCube"),
      fbb.CreateString("Default"), 0, true, fbb.CreateVector(cube_comps), 0,
      false));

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
  auto src =
      Fbs::CreateResourceRefDirect(fbb, cooked::Fnv1a64(res_path), res_path.c_str());

  // Rule 0: #row-container { flex-direction: row; width: 600px; height: 200px; }
  std::vector<flatbuffers::Offset<Fbs::CookedSimpleSelector>> r0_parts = {
      Fbs::CreateCookedSimpleSelectorDirect(fbb, "", "row-container", nullptr, 0,
                                            0)};
  std::vector<flatbuffers::Offset<Fbs::CookedComplexSelector>> r0_sels = {
      Fbs::CreateCookedComplexSelectorDirect(fbb, &r0_parts, nullptr, 10000,
                                             "#row-container")};
  std::vector<flatbuffers::Offset<Fbs::CookedTypedDeclaration>> r0_decls;
  r0_decls.push_back(Fbs::CreateCookedTypedDeclaration(
      fbb, Fbs::StylePropertyId::FlexDirection, Fbs::StyleValue::StyleEnumValue,
      Fbs::CreateStyleEnumValue(fbb, static_cast<int32_t>(UI::FlexDirection::kRow))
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

  // Rule 1: #left-panel { width: left_w; height: left_h; background-color: blue }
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

  // Rule 2: #right-panel { width: right_w; height: right_h; background-color: red }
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
  auto root =
      Fbs::CreateCookedStyleSheetDirect(fbb, 1, src, nullptr, &rules);
  Fbs::FinishCookedStyleSheetBuffer(fbb, root);

  const uint8_t* ptr = fbb.GetBufferPointer();
  return std::vector<uint8_t>(ptr, ptr + fbb.GetSize());
}

// Builds a CookedVisualTree ("MUIX") with row-container -> (left-panel, right-panel).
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
  nodes.push_back(Fbs::CreateCookedUxmlNodeDirect(
      fbb, 0, "VisualElement", &row_attrs, nullptr, nullptr, nullptr, nullptr,
      2));
  // 2: left-panel
  nodes.push_back(Fbs::CreateCookedUxmlNodeDirect(
      fbb, 1, "VisualElement", &left_attrs, nullptr, nullptr, nullptr, nullptr,
      3));
  // 3: right-panel (Button so it can be hovered/clicked in Preview Mode)
  nodes.push_back(Fbs::CreateCookedUxmlNodeDirect(
      fbb, 1, "Button", &right_attrs, nullptr, nullptr, nullptr, nullptr, 4));

  auto root =
      Fbs::CreateCookedVisualTreeDirect(fbb, 1, src, nullptr, &nodes);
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

  auto root = Fbs::CreateCookedAsset(fbb, 2, fbb.CreateString("Material"),
                                     cooked::Fnv1a64("Material"), ref,
                                     props_fbs, 0);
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
  auto w32 = [&](uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };
  auto w16 = [&](uint16_t v) { out.write(reinterpret_cast<const char*>(&v), 2); };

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
    sock_path_ =
        fs::temp_directory_path() / ("mrh_ipc_" + std::to_string(nonce) + ".sock");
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
    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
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
  ASSERT_TRUE(ipc.Call("SetProjectRoot",
                       json{{"project_root", tmp.path.string()},
                            {"cooked_profile", "desktop"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_EQ(resp["result"]["project_name"], "RuntimeHostTest");
  EXPECT_TRUE(resp["result"]["has_mproj"].get<bool>());

  // 3. LoadCookedMap (real FlatBuffers "MMAP" over MessagePack bin)
  const uint64_t kRootUid = 100;
  const uint64_t kCubeUid = 200;
  auto map_bytes = BuildCookedCubeMap(kRootUid, kCubeUid,
                                      glm::vec3(0.0f, 0.0f, 0.0f),
                                      glm::vec3(2.0f, 2.0f, 2.0f));
  ASSERT_TRUE(ipc.Call("LoadCookedMap",
                       json{{"flatbuf_bytes", MakeBinary(map_bytes)},
                            {"map_path", "res://maps/test.mmap"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_EQ(resp["result"]["node_count"], 2);
  EXPECT_EQ(resp["result"]["root_uid"], kRootUid);

  // 4. GetNodeBounds: 2x2x2 cube centered at origin -> [-1,-1,-1]..[1,1,1]
  ASSERT_TRUE(ipc.Call("GetNodeBounds",
                       json{{"uids", json::array({kCubeUid})}}, resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  ASSERT_EQ(resp["result"]["bounds"].size(), 1u);
  EXPECT_TRUE(resp["result"]["bounds"][0]["valid"].get<bool>());
  EXPECT_NEAR(resp["result"]["bounds"][0]["min"][0].get<float>(), -1.0f, 1e-3f);
  EXPECT_NEAR(resp["result"]["bounds"][0]["max"][0].get<float>(), 1.0f, 1e-3f);

  // 5. ApplySceneDelta: transform-only fast path moving cube to (5, 0, 0)
  ASSERT_TRUE(ipc.Call(
      "ApplySceneDelta",
      json{{"set_transforms",
            json::array({json{{"uid", kCubeUid},
                              {"position", json::array({5.0f, 0.0f, 0.0f})}}})}},
      resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_TRUE(resp["result"]["fast_path"].get<bool>());
  EXPECT_EQ(resp["result"]["applied_transforms"], 1);

  ASSERT_TRUE(ipc.Call("GetNodeBounds",
                       json{{"uids", json::array({kCubeUid})}}, resp, events));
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

  // 8. Raycast: ray along -Z from (0, 0, 10) hits TargetBox at (0, 0, 1), normal (0, 0, 1)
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
  void* mapped = mmap(nullptr, slot_bytes * 3u, PROT_READ, MAP_SHARED,
                      main_shm_fd, 0);
  ASSERT_NE(mapped, MAP_FAILED);
  const uint8_t* slot_ptr =
      static_cast<const uint8_t*>(mapped) + rendered_slot * slot_bytes;
  uint64_t computed_hash = Fnv1a64Update(kFnv1a64OffsetBasis, slot_ptr, slot_bytes);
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
  ASSERT_TRUE(
      ipc.Call("PickAt", json{{"x", 2.0f}, {"y", 2.0f}}, resp, events));
  ASSERT_TRUE(resp.value("ok", false));
  EXPECT_TRUE(resp["result"]["uid"].is_null());

  // 10. CaptureViewport -> valid PNG magic header & decodable dimensions!
  ASSERT_TRUE(ipc.Call("CaptureViewport",
                       json{{"width", 160},
                            {"height", 90},
                            {"format", "png"}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  std::vector<uint8_t> png_bytes;
  ASSERT_TRUE(ExtractBinary(resp["result"]["png_bytes"], png_bytes));
  ASSERT_GE(png_bytes.size(), 8u);
  static constexpr uint8_t kPngMagic[8] = {0x89, 'P', 'N', 'G',
                                           0x0D, 0x0A, 0x1A, 0x0A};
  EXPECT_EQ(std::memcmp(png_bytes.data(), kPngMagic, 8), 0);
  int dec_w = 0, dec_h = 0, dec_c = 0;
  stbi_uc* decoded = stbi_load_from_memory(
      png_bytes.data(), static_cast<int>(png_bytes.size()), &dec_w, &dec_h,
      &dec_c, 4);
  ASSERT_NE(decoded, nullptr);
  EXPECT_EQ(dec_w, 160);
  EXPECT_EQ(dec_h, 90);
  stbi_image_free(decoded);

  // 11. LoadCookedUi -> REAL Yoga flexbox layout rects + UiPreviewPointer/Key!
  ASSERT_TRUE(ipc.Call("ResizeSurface",
                       json{{"surface", "ui_builder"},
                            {"width", 600},
                            {"height", 200}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false));
  CloseEventFds(events);

  auto uss_bytes =
      BuildCookedTestStyleSheet("res://ui/hud.uss", 200.0f, 100.0f, 300.0f, 100.0f);
  auto uxml_bytes = BuildCookedTestUxml("res://ui/hud.uxml", "res://ui/hud.uss");
  ASSERT_TRUE(ipc.Call(
      "LoadCookedUi",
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
  ASSERT_TRUE(ipc.Call("ResizeSurface",
                       json{{"surface", "camera_preview"},
                            {"width", 160},
                            {"height", 90}},
                       resp, events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  CloseEventFds(events);

  ASSERT_TRUE(ipc.Call("RenderFrame", json{{"surface", "camera_preview"}}, resp,
                       events));
  ASSERT_TRUE(resp.value("ok", false)) << resp.dump();
  EXPECT_NE(resp["result"]["checksum"].get<uint64_t>(), 0u);
  CloseEventFds(events);

  ASSERT_TRUE(ipc.Call(
      "CaptureViewport",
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
  ASSERT_TRUE(session.HandleRequest(
      json{{"kind", "req"},
           {"id", 4},
           {"method", "Raycast"},
           {"params",
            {{"origin", json::array({0.0f, 0.0f, 0.0f})},
             {"dir", json::array({0.0f, 0.0f, 0.0f})}}}},
      should_exit, err));
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_FALSE(sent.back().value("ok", true));
}

#endif  // !defined(_WIN32)

}  // namespace
}  // namespace Mercury::runtime_host
