// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Engine/project component & asset reflection schema model and pure-Rust project validator.
//!
//! Mirrors C++ `Mercury::introspection` (`EngineSchemaJson`, `ValidateProject`, `Suggest`)
//! and `Mercury::TypeRegistry::LoadSchema` (`.mercury/scripts.mschema`).

mod registry;
mod suggest;
mod validator;

pub use registry::{
    AssetTypeSchema, ComponentSchema, FieldSchema, FieldType, MethodSchema, SchemaError,
    SchemaRegistry, json_to_mtext_value, mtext_value_to_json,
};
pub use suggest::{edit_distance, suggest, suggest_limit, suggest_res_path};
pub use validator::{Diagnostic, Severity, ValidationReport, validate_project};
