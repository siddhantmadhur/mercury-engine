// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * mpack_crypto.h
 *
 * Self-contained standard BLAKE3 (unkeyed 256-bit) and IETF ChaCha20
 * (RFC 8439, 256-bit key, 96-bit nonce, 32-bit block counter starting at 0)
 * for Mercury .mpk v2 integrity verification and payload decryption.
 */
#ifndef MERCURY_PACK_MPACK_CRYPTO_H
#define MERCURY_PACK_MPACK_CRYPTO_H

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>

namespace Mercury::mpack::detail {

inline uint32_t LoadLe32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

inline void StoreLe32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v & 0xFFu);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
  p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline uint32_t Rotr32(uint32_t x, unsigned n) {
  return (x >> n) | (x << (32u - n));
}

inline uint32_t Rotl32(uint32_t x, unsigned n) {
  return (x << n) | (x >> (32u - n));
}

// ============================================================================
// BLAKE3 (standard reference algorithm, 32-byte digest)
// ============================================================================
class Blake3Hasher {
 public:
  static constexpr size_t kOutLen = 32;
  static constexpr size_t kBlockLen = 64;
  static constexpr size_t kChunkLen = 1024;

  Blake3Hasher() {
    std::memcpy(key_words_, kIv, sizeof(kIv));
    chunk_state_ = ChunkState(key_words_, 0, 0);
  }

  void Update(const uint8_t* input, size_t len) {
    while (len > 0) {
      if (chunk_state_.Len() == kChunkLen) {
        std::array<uint32_t, 8> chunk_cv =
            chunk_state_.MakeOutput().ChainingValue();
        const uint64_t total_chunks = chunk_state_.chunk_counter + 1;
        AddChunkChainingValue(chunk_cv, total_chunks);
        chunk_state_ = ChunkState(key_words_, total_chunks, flags_);
      }
      const size_t want = kChunkLen - chunk_state_.Len();
      const size_t take = std::min(want, len);
      chunk_state_.Update(input, take);
      input += take;
      len -= take;
    }
  }

  void Update(std::string_view text) {
    Update(reinterpret_cast<const uint8_t*>(text.data()), text.size());
  }

  std::array<uint8_t, kOutLen> Finalize() const {
    Output output = chunk_state_.MakeOutput();
    size_t parent_nodes_remaining = cv_stack_len_;
    while (parent_nodes_remaining > 0) {
      --parent_nodes_remaining;
      output = ParentOutput(cv_stack_[parent_nodes_remaining],
                            output.ChainingValue(), key_words_, flags_);
    }
    return output.Root32Bytes();
  }

 private:
  static constexpr uint32_t kChunkStart = 1u << 0;
  static constexpr uint32_t kChunkEnd = 1u << 1;
  static constexpr uint32_t kParent = 1u << 2;
  static constexpr uint32_t kRoot = 1u << 3;

  static constexpr uint32_t kIv[8] = {
      0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au,
      0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u,
  };

  static constexpr uint8_t kMsgPermutation[16] = {
      2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8,
  };

  static void G(uint32_t state[16], size_t a, size_t b, size_t c, size_t d,
                uint32_t mx, uint32_t my) {
    state[a] = state[a] + state[b] + mx;
    state[d] = Rotr32(state[d] ^ state[a], 16);
    state[c] = state[c] + state[d];
    state[b] = Rotr32(state[b] ^ state[c], 12);
    state[a] = state[a] + state[b] + my;
    state[d] = Rotr32(state[d] ^ state[a], 8);
    state[c] = state[c] + state[d];
    state[b] = Rotr32(state[b] ^ state[c], 7);
  }

  static void Round(uint32_t state[16], const uint32_t m[16]) {
    // Mix columns.
    G(state, 0, 4, 8, 12, m[0], m[1]);
    G(state, 1, 5, 9, 13, m[2], m[3]);
    G(state, 2, 6, 10, 14, m[4], m[5]);
    G(state, 3, 7, 11, 15, m[6], m[7]);
    // Mix diagonals.
    G(state, 0, 5, 10, 15, m[8], m[9]);
    G(state, 1, 6, 11, 12, m[10], m[11]);
    G(state, 2, 7, 8, 13, m[12], m[13]);
    G(state, 3, 4, 9, 14, m[14], m[15]);
  }

  static void Permute(uint32_t m[16]) {
    uint32_t permuted[16];
    for (size_t i = 0; i < 16; ++i) {
      permuted[i] = m[kMsgPermutation[i]];
    }
    std::memcpy(m, permuted, sizeof(permuted));
  }

  static std::array<uint32_t, 16> Compress(const uint32_t chaining_value[8],
                                           const uint32_t block_words[16],
                                           uint64_t counter, uint32_t block_len,
                                           uint32_t flags) {
    uint32_t state[16] = {
        chaining_value[0],
        chaining_value[1],
        chaining_value[2],
        chaining_value[3],
        chaining_value[4],
        chaining_value[5],
        chaining_value[6],
        chaining_value[7],
        kIv[0],
        kIv[1],
        kIv[2],
        kIv[3],
        static_cast<uint32_t>(counter),
        static_cast<uint32_t>(counter >> 32),
        block_len,
        flags,
    };
    uint32_t block[16];
    std::memcpy(block, block_words, sizeof(block));

    for (int r = 0; r < 7; ++r) {
      Round(state, block);
      if (r < 6) Permute(block);
    }
    for (size_t i = 0; i < 8; ++i) {
      state[i] ^= state[i + 8];
      state[i + 8] ^= chaining_value[i];
    }
    std::array<uint32_t, 16> out;
    std::memcpy(out.data(), state, sizeof(state));
    return out;
  }

  static std::array<uint32_t, 8> First8Words(
      const std::array<uint32_t, 16>& compression_output) {
    std::array<uint32_t, 8> out;
    std::memcpy(out.data(), compression_output.data(), sizeof(out));
    return out;
  }

  static void WordsFromLittleEndianBytes(const uint8_t* bytes, size_t len,
                                         uint32_t* words) {
    for (size_t i = 0; i < len / 4; ++i) {
      words[i] = LoadLe32(bytes + i * 4);
    }
  }

  struct Output {
    uint32_t input_chaining_value[8];
    uint32_t block_words[16];
    uint64_t counter = 0;
    uint32_t block_len = 0;
    uint32_t flags = 0;

    std::array<uint32_t, 8> ChainingValue() const {
      return First8Words(Compress(input_chaining_value, block_words, counter,
                                  block_len, flags));
    }

    std::array<uint8_t, kOutLen> Root32Bytes() const {
      const auto words = Compress(input_chaining_value, block_words, 0,
                                  block_len, flags | kRoot);
      std::array<uint8_t, kOutLen> out{};
      for (size_t i = 0; i < 8; ++i) {
        StoreLe32(out.data() + i * 4, words[i]);
      }
      return out;
    }
  };

  struct ChunkState {
    uint32_t chaining_value[8]{};
    uint64_t chunk_counter = 0;
    uint8_t block[kBlockLen]{};
    uint8_t block_len = 0;
    uint8_t blocks_compressed = 0;
    uint32_t flags = 0;

    ChunkState() = default;
    ChunkState(const uint32_t key_words[8], uint64_t counter, uint32_t fl)
        : chunk_counter(counter), flags(fl) {
      std::memcpy(chaining_value, key_words, sizeof(chaining_value));
    }

    size_t Len() const {
      return kBlockLen * static_cast<size_t>(blocks_compressed) + block_len;
    }

    uint32_t StartFlag() const {
      return blocks_compressed == 0 ? kChunkStart : 0u;
    }

    void Update(const uint8_t* input, size_t len) {
      while (len > 0) {
        if (block_len == kBlockLen) {
          uint32_t block_words[16];
          WordsFromLittleEndianBytes(block, kBlockLen, block_words);
          const auto cv =
              First8Words(Compress(chaining_value, block_words, chunk_counter,
                                   kBlockLen, flags | StartFlag()));
          std::memcpy(chaining_value, cv.data(), sizeof(chaining_value));
          ++blocks_compressed;
          std::memset(block, 0, sizeof(block));
          block_len = 0;
        }
        const size_t want = kBlockLen - block_len;
        const size_t take = std::min(want, len);
        std::memcpy(block + block_len, input, take);
        block_len = static_cast<uint8_t>(block_len + take);
        input += take;
        len -= take;
      }
    }

    Output MakeOutput() const {
      Output out{};
      std::memcpy(out.input_chaining_value, chaining_value,
                  sizeof(chaining_value));
      WordsFromLittleEndianBytes(block, kBlockLen, out.block_words);
      out.counter = chunk_counter;
      out.block_len = block_len;
      out.flags = flags | StartFlag() | kChunkEnd;
      return out;
    }
  };

  static Output ParentOutput(const std::array<uint32_t, 8>& left_child_cv,
                             const std::array<uint32_t, 8>& right_child_cv,
                             const uint32_t key_words[8], uint32_t flags) {
    Output out{};
    std::memcpy(out.input_chaining_value, key_words,
                sizeof(out.input_chaining_value));
    std::memcpy(out.block_words, left_child_cv.data(), 8 * sizeof(uint32_t));
    std::memcpy(out.block_words + 8, right_child_cv.data(),
                8 * sizeof(uint32_t));
    out.counter = 0;
    out.block_len = kBlockLen;
    out.flags = kParent | flags;
    return out;
  }

  static std::array<uint32_t, 8> ParentCv(
      const std::array<uint32_t, 8>& left_child_cv,
      const std::array<uint32_t, 8>& right_child_cv,
      const uint32_t key_words[8], uint32_t flags) {
    return ParentOutput(left_child_cv, right_child_cv, key_words, flags)
        .ChainingValue();
  }

  void PushStack(const std::array<uint32_t, 8>& cv) {
    cv_stack_[cv_stack_len_++] = cv;
  }

  std::array<uint32_t, 8> PopStack() { return cv_stack_[--cv_stack_len_]; }

  void AddChunkChainingValue(std::array<uint32_t, 8> new_cv,
                             uint64_t total_chunks) {
    while ((total_chunks & 1ull) == 0) {
      new_cv = ParentCv(PopStack(), new_cv, key_words_, flags_);
      total_chunks >>= 1;
    }
    PushStack(new_cv);
  }

  ChunkState chunk_state_;
  uint32_t key_words_[8]{};
  std::array<uint32_t, 8> cv_stack_[54]{};
  uint8_t cv_stack_len_ = 0;
  uint32_t flags_ = 0;
};

inline std::array<uint8_t, 32> Blake3Hash(const uint8_t* data, size_t size) {
  Blake3Hasher hasher;
  if (size > 0) hasher.Update(data, size);
  return hasher.Finalize();
}

// ============================================================================
// IETF ChaCha20 (RFC 8439, 32-byte key, 12-byte nonce, counter starting at 0)
// Matches Rust `chacha20::ChaCha20::new(key, nonce).apply_keystream(buf)`.
// ============================================================================
inline void ChaCha20QuarterRound(uint32_t x[16], size_t a, size_t b, size_t c,
                                 size_t d) {
  x[a] += x[b];
  x[d] = Rotl32(x[d] ^ x[a], 16);
  x[c] += x[d];
  x[b] = Rotl32(x[b] ^ x[c], 12);
  x[a] += x[b];
  x[d] = Rotl32(x[d] ^ x[a], 8);
  x[c] += x[d];
  x[b] = Rotl32(x[b] ^ x[c], 7);
}

inline void ChaCha20ApplyKeystream(const std::array<uint8_t, 32>& key,
                                   const std::array<uint8_t, 12>& nonce,
                                   uint8_t* data, size_t size,
                                   uint32_t initial_counter = 0) {
  uint32_t state[16];
  // "expand 32-byte k"
  state[0] = 0x61707865u;
  state[1] = 0x3320646Eu;
  state[2] = 0x79622D32u;
  state[3] = 0x6B206574u;
  for (size_t i = 0; i < 8; ++i) {
    state[4 + i] = LoadLe32(key.data() + i * 4);
  }
  state[12] = initial_counter;
  state[13] = LoadLe32(nonce.data());
  state[14] = LoadLe32(nonce.data() + 4);
  state[15] = LoadLe32(nonce.data() + 8);

  uint8_t block[64];
  size_t pos = 0;
  while (pos < size) {
    uint32_t x[16];
    std::memcpy(x, state, sizeof(x));
    for (int i = 0; i < 10; ++i) {
      // Column round
      ChaCha20QuarterRound(x, 0, 4, 8, 12);
      ChaCha20QuarterRound(x, 1, 5, 9, 13);
      ChaCha20QuarterRound(x, 2, 6, 10, 14);
      ChaCha20QuarterRound(x, 3, 7, 11, 15);
      // Diagonal round
      ChaCha20QuarterRound(x, 0, 5, 10, 15);
      ChaCha20QuarterRound(x, 1, 6, 11, 12);
      ChaCha20QuarterRound(x, 2, 7, 8, 13);
      ChaCha20QuarterRound(x, 3, 4, 9, 14);
    }
    for (size_t i = 0; i < 16; ++i) {
      StoreLe32(block + i * 4, x[i] + state[i]);
    }
    const size_t take = std::min<size_t>(64, size - pos);
    for (size_t i = 0; i < take; ++i) {
      data[pos + i] ^= block[i];
    }
    pos += take;
    ++state[12];
  }
}

// Key verification tag stored in MIDX v2 header bytes [48..64]:
//   blake3(key[32] || nonce_salt[12] || "mercury-mpk-v2-key-check")[0..16]
inline std::array<uint8_t, 16> ComputeKeyCheck(
    const std::array<uint8_t, 32>& key,
    const std::array<uint8_t, 12>& nonce_salt) {
  Blake3Hasher hasher;
  hasher.Update(key.data(), key.size());
  hasher.Update(nonce_salt.data(), nonce_salt.size());
  hasher.Update("mercury-mpk-v2-key-check");
  const auto full = hasher.Finalize();
  std::array<uint8_t, 16> tag{};
  std::memcpy(tag.data(), full.data(), tag.size());
  return tag;
}

// Per-blob 12-byte ChaCha20 nonce:
//   blake3(nonce_salt[12] || archive_le16 || offset_le64)[0..12]
inline std::array<uint8_t, 12> DeriveBlobNonce(
    const std::array<uint8_t, 12>& nonce_salt, uint16_t archive_index,
    uint64_t offset) {
  uint8_t buf[12 + 2 + 8];
  std::memcpy(buf, nonce_salt.data(), 12);
  buf[12] = static_cast<uint8_t>(archive_index & 0xFFu);
  buf[13] = static_cast<uint8_t>((archive_index >> 8) & 0xFFu);
  for (int i = 0; i < 8; ++i) {
    buf[14 + i] = static_cast<uint8_t>((offset >> (8 * i)) & 0xFFu);
  }
  const auto full = Blake3Hash(buf, sizeof(buf));
  std::array<uint8_t, 12> nonce{};
  std::memcpy(nonce.data(), full.data(), nonce.size());
  return nonce;
}

inline std::optional<std::array<uint8_t, 32>> ParseHexKey(
    std::string_view hex) {
  if (hex.size() != 64) return std::nullopt;
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  std::array<uint8_t, 32> key{};
  for (size_t i = 0; i < 32; ++i) {
    const int hi = nibble(hex[i * 2]);
    const int lo = nibble(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return std::nullopt;
    key[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  return key;
}

}  // namespace Mercury::mpack::detail

#endif  // MERCURY_PACK_MPACK_CRYPTO_H
