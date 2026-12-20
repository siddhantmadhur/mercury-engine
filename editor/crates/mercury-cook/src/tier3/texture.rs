// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Image decoding, mipmap chain generation, and Khronos KTX2 v2.0 container writer.

use std::fs;
use std::path::Path;

use image::imageops::FilterType;
use image::{DynamicImage, GenericImageView};

use crate::error::{CookError, Result};
use crate::manifest::{TextureMetadata, mimport_path_for};

/// Khronos KTX2 12-byte magic identifier.
pub const KTX2_IDENTIFIER: [u8; 12] = [
    0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A,
];

/// `VK_FORMAT_R8G8B8A8_UNORM`
pub const VK_FORMAT_R8G8B8A8_UNORM: u32 = 37;
/// `VK_FORMAT_R8G8B8A8_SRGB`
pub const VK_FORMAT_R8G8B8A8_SRGB: u32 = 43;
/// `VK_FORMAT_R16G16B16A16_SFLOAT` (HDR equirectangular skyboxes / float textures)
pub const VK_FORMAT_R16G16B16A16_SFLOAT: u32 = 97;

/// KTX2 supercompression scheme: None (raw mip payloads).
pub const KTX2_SUPERCOMPRESSION_NONE: u32 = 0;
/// KTX2 supercompression scheme: Zstd per-mip compression.
pub const KTX2_SUPERCOMPRESSION_ZSTD: u32 = 2;

const MAX_DIMENSION: u32 = 16_384;
const MAX_MIP_LEVELS: usize = 16;

/// Import configuration controlling KTX2 cooking (optionally overridden by `<file>.mimport`).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct TextureImportOptions {
    pub srgb: bool,
    pub generate_mipmaps: bool,
    pub zstd_supercompression: bool,
    pub max_size: u32,
}

impl Default for TextureImportOptions {
    fn default() -> Self {
        Self {
            srgb: true,
            generate_mipmaps: true,
            zstd_supercompression: true,
            max_size: MAX_DIMENSION,
        }
    }
}

impl TextureImportOptions {
    /// Loads import overrides from sibling `<source_path>.mimport` if present.
    pub fn load_for_source(source_path: &Path) -> Self {
        let mut opts = Self::default();
        let mimport = mimport_path_for(source_path);
        let Ok(doc) = mercury_mtext::load_file(&mimport) else {
            return opts;
        };
        let sec = doc.find("mimport").or_else(|| doc.header());
        let Some(sec) = sec else {
            return opts;
        };
        if let Some(v) = mercury_mtext::find_key(sec, "srgb").and_then(|v| v.to_bool()) {
            opts.srgb = v;
        }
        if let Some(cs) = mercury_mtext::find_key(sec, "color_space").and_then(|v| v.as_str()) {
            if cs.eq_ignore_ascii_case("linear") || cs.eq_ignore_ascii_case("unorm") {
                opts.srgb = false;
            } else if cs.eq_ignore_ascii_case("srgb") {
                opts.srgb = true;
            }
        }
        if let Some(v) =
            mercury_mtext::find_key(sec, "generate_mipmaps").and_then(|v| v.to_bool())
        {
            opts.generate_mipmaps = v;
        }
        if let Some(v) = mercury_mtext::find_key(sec, "mipmaps").and_then(|v| v.to_bool()) {
            opts.generate_mipmaps = v;
        }
        if let Some(c) = mercury_mtext::find_key(sec, "compression").and_then(|v| v.as_str()) {
            if c.eq_ignore_ascii_case("none") || c.eq_ignore_ascii_case("raw") {
                opts.zstd_supercompression = false;
            } else if c.eq_ignore_ascii_case("zstd") {
                opts.zstd_supercompression = true;
            }
        }
        if let Some(ms) = mercury_mtext::find_key(sec, "max_size").and_then(|v| v.to_int())
            && ms >= 1
        {
            opts.max_size = (ms as u32).min(MAX_DIMENSION);
        }
        opts
    }
}

/// Output of cooking a texture into KTX2.
#[derive(Debug, Clone)]
pub struct CookedTextureOutput {
    pub bytes: Vec<u8>,
    pub metadata: TextureMetadata,
}

fn srgb_to_linear(c: u8) -> f32 {
    let s = f32::from(c) / 255.0;
    if s <= 0.04045 {
        s / 12.92
    } else {
        ((s + 0.055) / 1.055).powf(2.4)
    }
}

fn linear_to_srgb(l: f32) -> u8 {
    let l = l.clamp(0.0, 1.0);
    let s = if l <= 0.003_130_8 {
        l * 12.92
    } else {
        1.055 * l.powf(1.0 / 2.4) - 0.055
    };
    (s * 255.0 + 0.5).clamp(0.0, 255.0) as u8
}

/// Downsamples an RGBA8 image by 2x (clamping to min 1x1) using sRGB-aware box filtering when `srgb` is true.
fn downsample_rgba8(src: &[u8], w: u32, h: u32, srgb: bool) -> (Vec<u8>, u32, u32) {
    let nw = (w / 2).max(1);
    let nh = (h / 2).max(1);
    let mut dst = vec![0u8; (nw as usize) * (nh as usize) * 4];

    for y in 0..nh {
        let sy0 = (y * 2).min(h - 1);
        let sy1 = (sy0 + 1).min(h - 1);
        for x in 0..nw {
            let sx0 = (x * 2).min(w - 1);
            let sx1 = (sx0 + 1).min(w - 1);
            let coords = [(sx0, sy0), (sx1, sy0), (sx0, sy1), (sx1, sy1)];

            let out_idx = ((y * nw + x) as usize) * 4;
            if srgb {
                let mut r = 0.0f32;
                let mut g = 0.0f32;
                let mut b = 0.0f32;
                let mut a = 0.0f32;
                for (sx, sy) in coords {
                    let i = ((sy * w + sx) as usize) * 4;
                    r += srgb_to_linear(src[i]);
                    g += srgb_to_linear(src[i + 1]);
                    b += srgb_to_linear(src[i + 2]);
                    a += f32::from(src[i + 3]) / 255.0;
                }
                dst[out_idx] = linear_to_srgb(r * 0.25);
                dst[out_idx + 1] = linear_to_srgb(g * 0.25);
                dst[out_idx + 2] = linear_to_srgb(b * 0.25);
                dst[out_idx + 3] = ((a * 0.25) * 255.0 + 0.5).clamp(0.0, 255.0) as u8;
            } else {
                let mut sum = [0u32; 4];
                for (sx, sy) in coords {
                    let i = ((sy * w + sx) as usize) * 4;
                    for c in 0..4 {
                        sum[c] += u32::from(src[i + c]);
                    }
                }
                for c in 0..4 {
                    dst[out_idx + c] = ((sum[c] + 2) / 4) as u8;
                }
            }
        }
    }
    (dst, nw, nh)
}

/// Builds an exact spec-compliant 92-byte Khronos Data Format Descriptor (DFD v1.3) for R8G8B8A8.
fn build_rgba8_dfd_92(srgb: bool) -> Vec<u8> {
    let mut dfd = Vec::with_capacity(92);
    // Total DFD byte length (including this 4-byte field)
    dfd.extend_from_slice(&92u32.to_le_bytes());

    // Descriptor Block Header (24 bytes):
    // word 0: vendorId (0, 17 bits) | descriptorType (0, 15 bits)
    dfd.extend_from_slice(&0u32.to_le_bytes());
    // word 1: versionNumber (2, 16 bits) | descriptorBlockSize (88, 16 bits)
    let word1: u32 = 2 | (88u32 << 16);
    dfd.extend_from_slice(&word1.to_le_bytes());
    // word 2: colorModel (RGBSDA=1) | colorPrimaries (BT709=1) | transferFunction (SRGB=2 or LINEAR=1) | flags (0)
    let transfer: u32 = if srgb { 2 } else { 1 };
    let word2: u32 = 1u32 | (1u32 << 8) | (transfer << 16);
    dfd.extend_from_slice(&word2.to_le_bytes());
    // word 3: texelBlockDimension0..3 (all 0 = 1x1x1x1)
    dfd.extend_from_slice(&0u32.to_le_bytes());
    // word 4: bytesPlane0 = 4, bytesPlane1..3 = 0
    dfd.extend_from_slice(&4u32.to_le_bytes());
    // word 5: bytesPlane4..7 = 0
    dfd.extend_from_slice(&0u32.to_le_bytes());

    // 4 Sample Descriptions (16 bytes each = 64 bytes): R(0), G(1), B(2), A(15)
    let channels: [(u16, u8); 4] = [(0, 0), (8, 1), (16, 2), (24, 15)];
    for (bit_offset, channel_type) in channels {
        // word 0: bitOffset (16) | bitLength (7 = 8-1, 8) | channelType (8)
        let s0: u32 = u32::from(bit_offset) | (7u32 << 16) | (u32::from(channel_type) << 24);
        dfd.extend_from_slice(&s0.to_le_bytes());
        // word 1: samplePosition0..3 = 0
        dfd.extend_from_slice(&0u32.to_le_bytes());
        // word 2: sampleLower = 0
        dfd.extend_from_slice(&0u32.to_le_bytes());
        // word 3: sampleUpper = 255
        dfd.extend_from_slice(&255u32.to_le_bytes());
    }
    debug_assert_eq!(dfd.len(), 92);
    dfd
}

fn align4(n: usize) -> usize {
    (n + 3) & !3
}

/// Encodes a `DynamicImage` into a full mipmapped KTX2 v2.0 binary container.
pub fn encode_image_to_ktx2(
    mut img: DynamicImage,
    opts: TextureImportOptions,
    source_path: &Path,
) -> Result<CookedTextureOutput> {
    let (orig_w, orig_h) = img.dimensions();
    if orig_w == 0 || orig_h == 0 {
        return Err(CookError::TextureDecode {
            path: source_path.to_path_buf(),
            message: "texture has zero width or height".to_owned(),
        });
    }

    let max_dim = opts.max_size.clamp(1, MAX_DIMENSION);
    if orig_w > max_dim || orig_h > max_dim {
        img = img.resize(max_dim, max_dim, FilterType::Triangle);
    }

    let rgba = img.to_rgba8();
    let width = rgba.width();
    let height = rgba.height();

    // Generate mip chain: mip 0 (largest) .. mip N-1 (smallest, 1x1)
    let mut mips: Vec<Vec<u8>> = Vec::new();
    mips.push(rgba.into_raw());
    if opts.generate_mipmaps {
        let mut cw = width;
        let mut ch = height;
        while (cw > 1 || ch > 1) && mips.len() < MAX_MIP_LEVELS {
            let (next_data, nw, nh) = downsample_rgba8(mips.last().unwrap(), cw, ch, opts.srgb);
            mips.push(next_data);
            cw = nw;
            ch = nh;
        }
    }

    let level_count = mips.len();
    let vk_format = if opts.srgb {
        VK_FORMAT_R8G8B8A8_SRGB
    } else {
        VK_FORMAT_R8G8B8A8_UNORM
    };
    let supercompression = if opts.zstd_supercompression {
        KTX2_SUPERCOMPRESSION_ZSTD
    } else {
        KTX2_SUPERCOMPRESSION_NONE
    };

    // Compress each mip independently (Zstd or raw)
    let mut stored_mips: Vec<(Vec<u8>, u64)> = Vec::with_capacity(level_count);
    for mip in &mips {
        let uncompressed_len = mip.len() as u64;
        if opts.zstd_supercompression {
            let compressed =
                zstd::bulk::compress(mip, 3).map_err(|e| CookError::TextureDecode {
                    path: source_path.to_path_buf(),
                    message: format!("zstd compression failed: {e}"),
                })?;
            stored_mips.push((compressed, uncompressed_len));
        } else {
            stored_mips.push((mip.clone(), uncompressed_len));
        }
    }

    let dfd = build_rgba8_dfd_92(opts.srgb);
    let header_size = 80usize;
    let level_index_size = level_count * 24;
    let dfd_offset = header_size + level_index_size;
    let dfd_len = dfd.len();
    let mut cursor = align4(dfd_offset + dfd_len);

    // KTX2 spec: level payloads are stored smallest-to-largest (mip N-1 -> mip 0),
    // while the level index is ordered mip 0 -> mip N-1.
    let mut level_offsets = vec![(0u64, 0u64, 0u64); level_count];
    for level in (0..level_count).rev() {
        cursor = align4(cursor);
        let (ref payload, uncompressed_len) = stored_mips[level];
        level_offsets[level] = (cursor as u64, payload.len() as u64, uncompressed_len);
        cursor += payload.len();
    }

    let mut out = Vec::with_capacity(cursor);

    // 80-byte KTX2 header
    out.extend_from_slice(&KTX2_IDENTIFIER); // [0..12]
    out.extend_from_slice(&vk_format.to_le_bytes()); // [12..16] vkFormat
    out.extend_from_slice(&1u32.to_le_bytes()); // [16..20] typeSize (1 for 8-bit channels)
    out.extend_from_slice(&width.to_le_bytes()); // [20..24] pixelWidth
    out.extend_from_slice(&height.to_le_bytes()); // [24..28] pixelHeight
    out.extend_from_slice(&0u32.to_le_bytes()); // [28..32] pixelDepth (0 for 2D)
    out.extend_from_slice(&0u32.to_le_bytes()); // [32..36] layerCount (0 for non-array)
    out.extend_from_slice(&1u32.to_le_bytes()); // [36..40] faceCount
    out.extend_from_slice(&(level_count as u32).to_le_bytes()); // [40..44] levelCount
    out.extend_from_slice(&supercompression.to_le_bytes()); // [44..48] supercompressionScheme
    out.extend_from_slice(&(dfd_offset as u32).to_le_bytes()); // [48..52] dfdByteOffset
    out.extend_from_slice(&(dfd_len as u32).to_le_bytes()); // [52..56] dfdByteLength
    out.extend_from_slice(&0u32.to_le_bytes()); // [56..60] kvdByteOffset
    out.extend_from_slice(&0u32.to_le_bytes()); // [60..64] kvdByteLength
    out.extend_from_slice(&0u64.to_le_bytes()); // [64..72] sgdByteOffset
    out.extend_from_slice(&0u64.to_le_bytes()); // [72..80] sgdByteLength
    debug_assert_eq!(out.len(), 80);

    // Level index: mip 0 .. mip N-1
    for &(byte_offset, byte_length, uncompressed_byte_length) in &level_offsets {
        out.extend_from_slice(&byte_offset.to_le_bytes());
        out.extend_from_slice(&byte_length.to_le_bytes());
        out.extend_from_slice(&uncompressed_byte_length.to_le_bytes());
    }

    // DFD
    debug_assert_eq!(out.len(), dfd_offset);
    out.extend_from_slice(&dfd);

    // Level data: mip N-1 -> mip 0
    for level in (0..level_count).rev() {
        let (expected_off, _, _) = level_offsets[level];
        while (out.len() as u64) < expected_off {
            out.push(0);
        }
        debug_assert_eq!(out.len() as u64, expected_off);
        out.extend_from_slice(&stored_mips[level].0);
    }

    Ok(CookedTextureOutput {
        bytes: out,
        metadata: TextureMetadata {
            width,
            height,
            mip_levels: level_count as u32,
            vk_format,
            supercompression,
        },
    })
}

/// IEEE-754 binary32 -> binary16 conversion (clamped to finite half range `[-65504, 65504]`).
fn f32_to_f16(v: f32) -> u16 {
    let clamped = if v.is_finite() {
        v.clamp(-65504.0, 65504.0)
    } else if v.is_nan() {
        0.0
    } else if v.is_sign_negative() {
        -65504.0
    } else {
        65504.0
    };
    let bits = clamped.to_bits();
    let sign = ((bits >> 16) & 0x8000) as u16;
    let exp = ((bits >> 23) & 0xFF) as i32;
    let mant = bits & 0x007F_FFFF;

    if exp == 0 {
        return sign;
    }
    let half_exp = exp - 127 + 15;
    if half_exp <= 0 {
        if half_exp < -10 {
            return sign;
        }
        let m = (mant | 0x0080_0000) >> (1 - half_exp);
        let rounded = (m + 0x0000_1000) >> 13;
        return sign | (rounded as u16);
    }
    if half_exp >= 31 {
        return sign | 0x7BFF; // max finite half (65504)
    }
    let rounded_mant = mant + 0x0000_1000;
    if (rounded_mant & 0x0080_0000) != 0 {
        let next_exp = half_exp + 1;
        if next_exp >= 31 {
            return sign | 0x7BFF;
        }
        return sign | ((next_exp as u16) << 10);
    }
    sign | ((half_exp as u16) << 10) | ((rounded_mant >> 13) as u16)
}

fn build_rgba16f_dfd_92() -> Vec<u8> {
    let mut dfd = Vec::with_capacity(92);
    dfd.extend_from_slice(&92u32.to_le_bytes()); // dfdTotalSize
    dfd.extend_from_slice(&0u32.to_le_bytes()); // vendorId | descriptorType
    dfd.extend_from_slice(&(2u32 | (88u32 << 16)).to_le_bytes()); // version=2, blockSize=88
    // colorModel=RGBSDA(1) | colorPrimaries=BT709(1) | transferFunction=LINEAR(1)
    dfd.extend_from_slice(&(1u32 | (1u32 << 8) | (1u32 << 16)).to_le_bytes());
    dfd.extend_from_slice(&0u32.to_le_bytes()); // texelBlockDimension = 1x1x1x1
    dfd.extend_from_slice(&8u32.to_le_bytes()); // bytesPlane0 = 8 (4 * f16)
    dfd.extend_from_slice(&0u32.to_le_bytes()); // bytesPlane4..7 = 0

    // 4 float16 signed samples: R(0), G(1), B(2), A(15) with float(0x80)|signed(0x40)
    let channels: [(u16, u8); 4] = [(0, 0xC0), (16, 0xC1), (32, 0xC2), (48, 0xCF)];
    let lower = (-1.0f32).to_bits();
    let upper = 1.0f32.to_bits();
    for (bit_offset, channel_type) in channels {
        let s0: u32 = u32::from(bit_offset) | (15u32 << 16) | (u32::from(channel_type) << 24);
        dfd.extend_from_slice(&s0.to_le_bytes());
        dfd.extend_from_slice(&0u32.to_le_bytes());
        dfd.extend_from_slice(&lower.to_le_bytes());
        dfd.extend_from_slice(&upper.to_le_bytes());
    }
    debug_assert_eq!(dfd.len(), 92);
    dfd
}

fn encode_hdr_to_ktx2(
    raw_bytes: &[u8],
    opts: TextureImportOptions,
    source_path: &Path,
) -> Result<CookedTextureOutput> {
    let decoder = image::codecs::hdr::HdrDecoder::new(std::io::Cursor::new(raw_bytes)).map_err(
        |e| CookError::TextureDecode {
            path: source_path.to_path_buf(),
            message: format!("HDR decode failed: {e}"),
        },
    )?;
    let mut img = DynamicImage::from_decoder(decoder).map_err(|e| CookError::TextureDecode {
        path: source_path.to_path_buf(),
        message: format!("HDR image load failed: {e}"),
    })?;

    let (orig_w, orig_h) = img.dimensions();
    if orig_w == 0 || orig_h == 0 {
        return Err(CookError::TextureDecode {
            path: source_path.to_path_buf(),
            message: "HDR texture has zero width or height".to_owned(),
        });
    }
    // Cap equirectangular HDR textures to max_size (default 4096 if unconfigured to stay well
    // within KTX2 256 MiB decoded budget: 4096x2048x8 = 64 MiB).
    let max_dim = opts.max_size.clamp(1, 4096);
    if orig_w > max_dim || orig_h > max_dim {
        img = img.resize(max_dim, max_dim, FilterType::Triangle);
    }

    let rgb32f = img.into_rgb32f();
    let width = rgb32f.width();
    let height = rgb32f.height();
    let mut mip0 = Vec::with_capacity((width as usize) * (height as usize) * 8);
    let one_f16 = f32_to_f16(1.0).to_le_bytes();
    for px in rgb32f.pixels() {
        mip0.extend_from_slice(&f32_to_f16(px[0]).to_le_bytes());
        mip0.extend_from_slice(&f32_to_f16(px[1]).to_le_bytes());
        mip0.extend_from_slice(&f32_to_f16(px[2]).to_le_bytes());
        mip0.extend_from_slice(&one_f16);
    }

    let uncompressed_len = mip0.len() as u64;
    let supercompression = if opts.zstd_supercompression {
        KTX2_SUPERCOMPRESSION_ZSTD
    } else {
        KTX2_SUPERCOMPRESSION_NONE
    };
    let payload = if opts.zstd_supercompression {
        zstd::bulk::compress(&mip0, 3).map_err(|e| CookError::TextureDecode {
            path: source_path.to_path_buf(),
            message: format!("zstd compression failed: {e}"),
        })?
    } else {
        mip0
    };

    let dfd = build_rgba16f_dfd_92();
    let header_size = 80usize;
    let level_index_size = 24usize;
    let dfd_offset = header_size + level_index_size;
    let dfd_len = dfd.len();
    let data_offset = align4(dfd_offset + dfd_len);

    let mut out = Vec::with_capacity(data_offset + payload.len());
    out.extend_from_slice(&KTX2_IDENTIFIER);
    out.extend_from_slice(&VK_FORMAT_R16G16B16A16_SFLOAT.to_le_bytes());
    out.extend_from_slice(&2u32.to_le_bytes()); // typeSize = 2 bytes per f16 channel
    out.extend_from_slice(&width.to_le_bytes());
    out.extend_from_slice(&height.to_le_bytes());
    out.extend_from_slice(&0u32.to_le_bytes());
    out.extend_from_slice(&0u32.to_le_bytes());
    out.extend_from_slice(&1u32.to_le_bytes());
    out.extend_from_slice(&1u32.to_le_bytes()); // levelCount = 1
    out.extend_from_slice(&supercompression.to_le_bytes());
    out.extend_from_slice(&(dfd_offset as u32).to_le_bytes());
    out.extend_from_slice(&(dfd_len as u32).to_le_bytes());
    out.extend_from_slice(&0u32.to_le_bytes());
    out.extend_from_slice(&0u32.to_le_bytes());
    out.extend_from_slice(&0u64.to_le_bytes());
    out.extend_from_slice(&0u64.to_le_bytes());
    debug_assert_eq!(out.len(), 80);

    out.extend_from_slice(&(data_offset as u64).to_le_bytes());
    out.extend_from_slice(&(payload.len() as u64).to_le_bytes());
    out.extend_from_slice(&uncompressed_len.to_le_bytes());
    out.extend_from_slice(&dfd);
    while out.len() < data_offset {
        out.push(0);
    }
    out.extend_from_slice(&payload);

    Ok(CookedTextureOutput {
        bytes: out,
        metadata: TextureMetadata {
            width,
            height,
            mip_levels: 1,
            vk_format: VK_FORMAT_R16G16B16A16_SFLOAT,
            supercompression,
        },
    })
}

/// Decodes raw image bytes and cooks them into a KTX2 container.
pub fn cook_texture_bytes(
    raw_bytes: &[u8],
    opts: TextureImportOptions,
    source_path: &Path,
) -> Result<CookedTextureOutput> {
    let is_hdr = source_path
        .extension()
        .and_then(|e| e.to_str())
        .is_some_and(|e| e.eq_ignore_ascii_case("hdr"))
        || raw_bytes.starts_with(b"#?RADIANCE")
        || raw_bytes.starts_with(b"#?RGBE");
    if is_hdr {
        return encode_hdr_to_ktx2(raw_bytes, opts, source_path);
    }
    let img = image::load_from_memory(raw_bytes).map_err(|e| CookError::TextureDecode {
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;
    encode_image_to_ktx2(img, opts, source_path)
}

/// Cooks an image file from disk (reading optional sibling `.mimport` settings) into KTX2.
pub fn cook_texture(source_path: &Path) -> Result<CookedTextureOutput> {
    let raw = fs::read(source_path).map_err(|source| CookError::Io {
        path: source_path.to_path_buf(),
        source,
    })?;
    let opts = TextureImportOptions::load_for_source(source_path);
    cook_texture_bytes(&raw, opts, source_path)
}

/// Parsed KTX2 level index entry for verification/inspection.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Ktx2LevelIndex {
    pub byte_offset: u64,
    pub byte_length: u64,
    pub uncompressed_byte_length: u64,
}

/// Parsed KTX2 header + level index for verification/inspection.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Ktx2Info {
    pub vk_format: u32,
    pub type_size: u32,
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub layer_count: u32,
    pub face_count: u32,
    pub level_count: u32,
    pub supercompression_scheme: u32,
    pub dfd_offset: u32,
    pub dfd_length: u32,
    pub levels: Vec<Ktx2LevelIndex>,
}

/// Parses and validates a KTX2 v2.0 buffer's header, DFD bounds, and level index.
pub fn parse_ktx2(bytes: &[u8]) -> std::result::Result<Ktx2Info, String> {
    if bytes.len() < 80 {
        return Err("buffer shorter than 80-byte KTX2 header".to_owned());
    }
    if bytes[..12] != KTX2_IDENTIFIER {
        return Err("invalid KTX2 magic identifier".to_owned());
    }
    let u32_at = |off: usize| -> u32 {
        u32::from_le_bytes(bytes[off..off + 4].try_into().unwrap())
    };
    let u64_at = |off: usize| -> u64 {
        u64::from_le_bytes(bytes[off..off + 8].try_into().unwrap())
    };

    let vk_format = u32_at(12);
    let type_size = u32_at(16);
    let width = u32_at(20);
    let height = u32_at(24);
    let depth = u32_at(28);
    let layer_count = u32_at(32);
    let face_count = u32_at(36);
    let level_count = u32_at(40);
    let supercompression_scheme = u32_at(44);
    let dfd_offset = u32_at(48);
    let dfd_length = u32_at(52);

    if level_count == 0 || level_count as usize > MAX_MIP_LEVELS {
        return Err(format!("invalid levelCount {level_count}"));
    }
    let index_end = 80 + (level_count as usize) * 24;
    if bytes.len() < index_end {
        return Err("truncated KTX2 level index".to_owned());
    }
    if dfd_length > 0 && (dfd_offset as usize + dfd_length as usize) > bytes.len() {
        return Err("DFD out of bounds".to_owned());
    }

    let mut levels = Vec::with_capacity(level_count as usize);
    for i in 0..(level_count as usize) {
        let base = 80 + i * 24;
        let byte_offset = u64_at(base);
        let byte_length = u64_at(base + 8);
        let uncompressed_byte_length = u64_at(base + 16);
        let end = byte_offset
            .checked_add(byte_length)
            .ok_or_else(|| "level offset overflow".to_owned())?;
        if end as usize > bytes.len() {
            return Err(format!("level {i} out of bounds"));
        }
        levels.push(Ktx2LevelIndex {
            byte_offset,
            byte_length,
            uncompressed_byte_length,
        });
    }

    Ok(Ktx2Info {
        vk_format,
        type_size,
        width,
        height,
        depth,
        layer_count,
        face_count,
        level_count,
        supercompression_scheme,
        dfd_offset,
        dfd_length,
        levels,
    })
}
