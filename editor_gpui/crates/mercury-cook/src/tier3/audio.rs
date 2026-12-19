// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Tier 3 audio validation, metadata extraction, and pass-through packaging for `miniaudio`.

use std::fs;
use std::path::Path;

use crate::error::{CookError, Result};
use crate::manifest::AudioMetadata;

/// Output of cooking an audio file (validated pass-through stream + extracted metadata).
#[derive(Debug, Clone)]
pub struct CookedAudioOutput {
    pub bytes: Vec<u8>,
    pub metadata: AudioMetadata,
}

fn parse_wav(bytes: &[u8], path: &Path) -> Result<AudioMetadata> {
    if bytes.len() < 12 || &bytes[0..4] != b"RIFF" || &bytes[8..12] != b"WAVE" {
        return Err(CookError::AudioInvalid {
            path: path.to_path_buf(),
            message: "missing RIFF/WAVE header".to_owned(),
        });
    }

    let mut channels: Option<u16> = None;
    let mut sample_rate: Option<u32> = None;
    let mut block_align: Option<u16> = None;
    let mut bits_per_sample: Option<u16> = None;
    let mut data_size: u64 = 0;

    let mut pos = 12usize;
    while pos + 8 <= bytes.len() {
        let id = &bytes[pos..pos + 4];
        let chunk_size = u32::from_le_bytes(bytes[pos + 4..pos + 8].try_into().unwrap()) as usize;
        pos += 8;
        let chunk_end = pos.saturating_add(chunk_size).min(bytes.len());
        if id == b"fmt " && chunk_end - pos >= 16 {
            channels = Some(u16::from_le_bytes(bytes[pos + 2..pos + 4].try_into().unwrap()));
            sample_rate = Some(u32::from_le_bytes(bytes[pos + 4..pos + 8].try_into().unwrap()));
            block_align = Some(u16::from_le_bytes(
                bytes[pos + 12..pos + 14].try_into().unwrap(),
            ));
            bits_per_sample = Some(u16::from_le_bytes(
                bytes[pos + 14..pos + 16].try_into().unwrap(),
            ));
        } else if id == b"data" {
            data_size = (chunk_end - pos) as u64;
        }
        // Chunks are 2-byte padded in RIFF.
        pos = pos.saturating_add(chunk_size + (chunk_size & 1));
    }

    let channels = channels.ok_or_else(|| CookError::AudioInvalid {
        path: path.to_path_buf(),
        message: "WAV missing fmt chunk".to_owned(),
    })?;
    let sample_rate = sample_rate.unwrap_or(0);
    if channels == 0 || sample_rate == 0 {
        return Err(CookError::AudioInvalid {
            path: path.to_path_buf(),
            message: "WAV has zero channels or sample rate".to_owned(),
        });
    }

    let frame_bytes = block_align
        .filter(|&ba| ba > 0)
        .map(u64::from)
        .or_else(|| {
            let bps = u64::from(bits_per_sample.unwrap_or(16));
            let b = u64::from(channels) * (bps / 8).max(1);
            (b > 0).then_some(b)
        })
        .unwrap_or(1);

    let frame_count = data_size / frame_bytes;
    let duration_secs = frame_count as f64 / f64::from(sample_rate);

    Ok(AudioMetadata {
        format: "wav".to_owned(),
        channels,
        sample_rate,
        frame_count,
        duration_secs,
    })
}

fn parse_flac(bytes: &[u8], path: &Path) -> Result<AudioMetadata> {
    if bytes.len() < 42 || &bytes[0..4] != b"fLaC" {
        return Err(CookError::AudioInvalid {
            path: path.to_path_buf(),
            message: "missing fLaC magic header".to_owned(),
        });
    }
    let block_type = bytes[4] & 0x7F;
    let block_len = ((bytes[5] as usize) << 16) | ((bytes[6] as usize) << 8) | (bytes[7] as usize);
    if block_type != 0 || block_len < 34 || bytes.len() < 8 + 34 {
        return Err(CookError::AudioInvalid {
            path: path.to_path_buf(),
            message: "FLAC missing STREAMINFO metadata block".to_owned(),
        });
    }
    let si = &bytes[8..8 + 34];
    // STREAMINFO bytes 10..18: 20-bit sample rate, 3-bit (channels-1), 5-bit (bps-1), 36-bit total samples
    let sample_rate =
        (u32::from(si[10]) << 12) | (u32::from(si[11]) << 4) | (u32::from(si[12]) >> 4);
    let channels = (((si[12] >> 1) & 0x07) + 1) as u16;
    let total_samples = ((u64::from(si[13] & 0x0F)) << 32)
        | (u64::from(si[14]) << 24)
        | (u64::from(si[15]) << 16)
        | (u64::from(si[16]) << 8)
        | u64::from(si[17]);

    if sample_rate == 0 {
        return Err(CookError::AudioInvalid {
            path: path.to_path_buf(),
            message: "FLAC has zero sample rate".to_owned(),
        });
    }
    let duration_secs = total_samples as f64 / f64::from(sample_rate);
    Ok(AudioMetadata {
        format: "flac".to_owned(),
        channels,
        sample_rate,
        frame_count: total_samples,
        duration_secs,
    })
}

fn parse_ogg(bytes: &[u8], path: &Path) -> Result<AudioMetadata> {
    if bytes.len() < 28 || &bytes[0..4] != b"OggS" {
        return Err(CookError::AudioInvalid {
            path: path.to_path_buf(),
            message: "missing OggS capture pattern".to_owned(),
        });
    }
    let seg_count = bytes[26] as usize;
    let header_end = 27 + seg_count;
    if bytes.len() < header_end {
        return Err(CookError::AudioInvalid {
            path: path.to_path_buf(),
            message: "truncated Ogg page header".to_owned(),
        });
    }
    let payload = &bytes[header_end..];
    let (channels, sample_rate) = if payload.len() >= 16 && &payload[0..7] == b"\x01vorbis" {
        let ch = u16::from(payload[11]);
        let sr = u32::from_le_bytes(payload[12..16].try_into().unwrap());
        (ch, sr)
    } else if payload.len() >= 16 && &payload[0..8] == b"OpusHead" {
        let ch = u16::from(payload[9]);
        (ch, 48_000u32)
    } else {
        (2, 44_100)
    };

    // Scan backward for the last OggS page to read its granule position (frame count).
    let mut frame_count = 0u64;
    if bytes.len() >= 14 {
        let scan_start = bytes.len().saturating_sub(65_536);
        for i in (scan_start..=bytes.len() - 14).rev() {
            if &bytes[i..i + 4] == b"OggS" {
                let granule = u64::from_le_bytes(bytes[i + 6..i + 14].try_into().unwrap());
                if granule != u64::MAX {
                    frame_count = granule;
                    break;
                }
            }
        }
    }

    let duration_secs = if sample_rate > 0 {
        frame_count as f64 / f64::from(sample_rate)
    } else {
        0.0
    };

    Ok(AudioMetadata {
        format: "ogg".to_owned(),
        channels,
        sample_rate,
        frame_count,
        duration_secs,
    })
}

fn parse_mp3(bytes: &[u8], path: &Path) -> Result<AudioMetadata> {
    if bytes.len() < 4 {
        return Err(CookError::AudioInvalid {
            path: path.to_path_buf(),
            message: "MP3 file is too short".to_owned(),
        });
    }
    let mut offset = 0usize;
    if bytes.len() >= 10 && &bytes[0..3] == b"ID3" {
        let size = (((bytes[6] & 0x7F) as usize) << 21)
            | (((bytes[7] & 0x7F) as usize) << 14)
            | (((bytes[8] & 0x7F) as usize) << 7)
            | ((bytes[9] & 0x7F) as usize);
        offset = (10 + size).min(bytes.len());
    }

    // Locate first MPEG audio frame sync (11 set bits: 0xFF, (b & 0xE0) == 0xE0)
    let mut found = None;
    let search_end = (offset + 4096).min(bytes.len().saturating_sub(4));
    for i in offset..=search_end {
        if bytes[i] == 0xFF && (bytes[i + 1] & 0xE0) == 0xE0 {
            let version_bits = (bytes[i + 1] >> 3) & 0x03;
            let layer_bits = (bytes[i + 1] >> 1) & 0x03;
            let sr_idx = ((bytes[i + 2] >> 2) & 0x03) as usize;
            let channel_mode = (bytes[i + 3] >> 6) & 0x03;
            if version_bits != 1 && layer_bits != 0 && sr_idx < 3 {
                let sample_rate = match version_bits {
                    3 => [44_100u32, 48_000, 32_000][sr_idx], // MPEG1
                    2 => [22_050u32, 24_000, 16_000][sr_idx], // MPEG2
                    0 => [11_025u32, 12_000, 8_000][sr_idx],  // MPEG2.5
                    _ => 44_100,
                };
                let channels = if channel_mode == 3 { 1 } else { 2 };
                let bitrate_idx = ((bytes[i + 2] >> 4) & 0x0F) as usize;
                let bitrate_kbps: u32 = if version_bits == 3 && layer_bits == 1 {
                    [
                        0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0,
                    ][bitrate_idx]
                } else {
                    128
                };
                let audio_bytes = bytes.len().saturating_sub(i) as f64;
                let duration_secs = if bitrate_kbps > 0 {
                    (audio_bytes * 8.0) / (f64::from(bitrate_kbps) * 1000.0)
                } else {
                    0.0
                };
                let frame_count = (duration_secs * f64::from(sample_rate)).round() as u64;
                found = Some(AudioMetadata {
                    format: "mp3".to_owned(),
                    channels,
                    sample_rate,
                    frame_count,
                    duration_secs,
                });
                break;
            }
        }
    }

    found.ok_or_else(|| CookError::AudioInvalid {
        path: path.to_path_buf(),
        message: "no valid MPEG audio frame sync found".to_owned(),
    })
}

/// Validates audio bytes based on file extension, extracts `AudioMetadata`, and returns pass-through bytes.
pub fn cook_audio_bytes(bytes: Vec<u8>, source_path: &Path) -> Result<CookedAudioOutput> {
    let ext = source_path
        .extension()
        .and_then(|e| e.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    let metadata = match ext.as_str() {
        "wav" => parse_wav(&bytes, source_path)?,
        "flac" => parse_flac(&bytes, source_path)?,
        "ogg" => parse_ogg(&bytes, source_path)?,
        "mp3" => parse_mp3(&bytes, source_path)?,
        other => {
            return Err(CookError::AudioInvalid {
                path: source_path.to_path_buf(),
                message: format!("unsupported audio format \".{other}\""),
            });
        }
    };
    Ok(CookedAudioOutput { bytes, metadata })
}

/// Loads, validates, and packages an audio file from disk.
pub fn cook_audio(source_path: &Path) -> Result<CookedAudioOutput> {
    let bytes = fs::read(source_path).map_err(|source| CookError::Io {
        path: source_path.to_path_buf(),
        source,
    })?;
    cook_audio_bytes(bytes, source_path)
}
