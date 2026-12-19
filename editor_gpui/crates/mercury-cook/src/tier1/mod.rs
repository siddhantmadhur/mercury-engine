// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Tier 1 asset cookers: `.mproj`, `.mmap`, `.mprefab`, `.masset`, `.manim`, `.minput` -> FlatBuffers `.mbin`.

pub mod animator;
pub mod asset;
pub mod input_actions;
pub mod map;
pub mod project;

pub use animator::cook_animator;
pub use asset::{CookedAssetOutput, cook_asset};
pub use input_actions::cook_input_actions;
pub use map::{CookedMapOutput, PrefabResolver, cook_map, cook_map_from_str};
pub use project::cook_project;
