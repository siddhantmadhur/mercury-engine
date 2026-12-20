// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Tier 3 asset cookers: Textures (KTX2), Audio (validation + metadata), and 3D Models (`mercury_model_cook`).

pub mod audio;
pub mod model;
pub mod texture;

pub use audio::{CookedAudioOutput, cook_audio};
pub use model::{CookedModelOutput, cook_model, resolve_model_cook_bin};
pub use texture::{
    CookedTextureOutput, KTX2_IDENTIFIER, KTX2_SUPERCOMPRESSION_NONE, KTX2_SUPERCOMPRESSION_ZSTD,
    Ktx2Info, Ktx2LevelIndex, TextureImportOptions, VK_FORMAT_R8G8B8A8_SRGB,
    VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT, cook_texture, cook_texture_bytes,
    parse_ktx2,
};
