// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::collections::BTreeSet;
use std::path::Path;

use flatbuffers::FlatBufferBuilder;
use mercury_fbs::{
    CookedAsset, CookedAssetArgs, cooked_asset_buffer_has_identifier, finish_cooked_asset_buffer,
    fnv1a_64, root_as_cooked_asset,
};
use mercury_mtext::{KeySpec, Value, accept_misplaced_keys};

use crate::error::{CookError, Result};
use crate::fbs_util::{build_property_list, make_resource_ref};

const MASSET_SPEC: KeySpec<'static> = KeySpec {
    tag: "masset",
    attributes: &["format", "editor_version", "type"],
    properties: &[],
    open_properties: true,
};

/// Result of cooking a `.masset` file.
#[derive(Debug, Clone)]
pub struct CookedAssetOutput {
    pub bytes: Vec<u8>,
    /// Resource paths referenced by this asset's properties.
    pub dependencies: Vec<String>,
}

fn collect_resource_deps(value: &Value, out: &mut BTreeSet<String>, depth: usize) {
    if depth >= 128 {
        return;
    }
    match value {
        Value::ResourceRef(p) if !p.is_empty() => {
            out.insert(p.clone());
        }
        Value::Array(items) => {
            for item in items {
                collect_resource_deps(item, out, depth + 1);
            }
        }
        Value::Table(map) => {
            for item in map.values() {
                collect_resource_deps(item, out, depth + 1);
            }
        }
        _ => {}
    }
}

/// Cooks a `.masset` source string into a verified `CookedAsset` (`"MAST"`) FlatBuffers binary.
pub fn cook_asset(source: &str, res_path: &str, source_path: &Path) -> Result<CookedAssetOutput> {
    let mut doc = mercury_mtext::parse(source).map_err(|e| CookError::MtextParse {
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;

    let header = doc
        .find_mut("masset")
        .ok_or_else(|| CookError::InvalidAsset {
            kind: "masset",
            path: source_path.to_path_buf(),
            message: "missing [masset] header".to_owned(),
        })?;
    accept_misplaced_keys(header, &MASSET_SPEC);

    let format_version = header.attributes.get_int("format", 2).max(1) as u32;
    let type_name = header.attributes.get_string("type", "");
    let type_hash = if type_name.is_empty() {
        0
    } else {
        fnv1a_64(type_name.as_bytes())
    };

    let mut dep_set = BTreeSet::new();
    for prop in header.properties.iter() {
        collect_resource_deps(&prop.value, &mut dep_set, 0);
    }
    let dependencies: Vec<String> = dep_set.into_iter().collect();

    let mut fbb = FlatBufferBuilder::with_capacity(512);
    let type_name_off = (!type_name.is_empty()).then(|| fbb.create_string(&type_name));
    let resource = make_resource_ref(&mut fbb, res_path);
    let props = build_property_list(&mut fbb, &header.properties);
    let properties = (!props.is_empty()).then(|| fbb.create_vector(&props));

    let dep_refs: Vec<_> = dependencies
        .iter()
        .filter_map(|p| make_resource_ref(&mut fbb, p))
        .collect();
    let deps_vec = (!dep_refs.is_empty()).then(|| fbb.create_vector(&dep_refs));

    let root = CookedAsset::create(
        &mut fbb,
        &CookedAssetArgs {
            format_version,
            type_name: type_name_off,
            type_hash,
            resource,
            properties,
            dependencies: deps_vec,
        },
    );
    finish_cooked_asset_buffer(&mut fbb, root);
    let bytes = fbb.finished_data().to_vec();

    if !cooked_asset_buffer_has_identifier(&bytes) {
        return Err(CookError::FlatBufferVerify {
            kind: "masset",
            path: source_path.to_path_buf(),
            message: "missing MAST file identifier".to_owned(),
        });
    }
    root_as_cooked_asset(&bytes).map_err(|e| CookError::FlatBufferVerify {
        kind: "masset",
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;

    Ok(CookedAssetOutput {
        bytes,
        dependencies,
    })
}
