// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Engine & project reflection schema data model, JSON loader, runtime-host cache,
//! and `.mercury/scripts.mschema` merger.

use std::fmt;
use std::fs;
use std::io::Write as _;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::{SystemTime, UNIX_EPOCH};

use mercury_mtext::{Color, Quat, Value, Vec2, Vec3, Vec4};
use serde::{Deserialize, Serialize};

/// Errors produced while loading or merging schemas.
#[derive(Debug, thiserror::Error)]
pub enum SchemaError {
    #[error("I/O error for {path}: {source}")]
    Io {
        path: PathBuf,
        #[source]
        source: std::io::Error,
    },
    #[error("JSON parse error: {0}")]
    Json(#[from] serde_json::Error),
    #[error("mtext parse error: {0}")]
    Mtext(#[from] mercury_mtext::ParseError),
    #[error("failed to invoke runtime host '{binary}': {message}")]
    RuntimeHost { binary: PathBuf, message: String },
}

/// Reflected field type matching `Mercury::FieldType` (`mercury/scripting/reflection.h`).
#[derive(Debug, Clone, PartialEq, Eq, Hash)]
pub enum FieldType {
    Bool,
    Int,
    Float,
    String,
    Vector2,
    Vector3,
    Vector4,
    Quat,
    Color,
    NodePath,
    Resource,
    Enum,
    List,
    Event,
    Unknown(String),
}

impl FieldType {
    pub fn as_str(&self) -> &str {
        match self {
            Self::Bool => "bool",
            Self::Int => "int",
            Self::Float => "float",
            Self::String => "string",
            Self::Vector2 => "Vector2",
            Self::Vector3 => "Vector3",
            Self::Vector4 => "Vector4",
            Self::Quat => "Quat",
            Self::Color => "Color",
            Self::NodePath => "NodePath",
            Self::Resource => "Resource",
            Self::Enum => "enum",
            Self::List => "list",
            Self::Event => "event",
            Self::Unknown(s) => s.as_str(),
        }
    }

    pub fn from_type_name(name: &str) -> Self {
        match name {
            "bool" => Self::Bool,
            "int" => Self::Int,
            "float" => Self::Float,
            "string" => Self::String,
            "Vector2" => Self::Vector2,
            "Vector3" => Self::Vector3,
            "Vector4" => Self::Vector4,
            "Quat" => Self::Quat,
            "Color" => Self::Color,
            "NodePath" => Self::NodePath,
            "Resource" => Self::Resource,
            "enum" => Self::Enum,
            "list" => Self::List,
            "event" => Self::Event,
            other => Self::Unknown(other.to_owned()),
        }
    }

    /// Infers field type from an `mtext` default value, matching `Mercury::FieldTypeOf`.
    pub fn from_mtext_value(value: &Value) -> Self {
        match value {
            Value::Bool(_) => Self::Bool,
            Value::Int(_) => Self::Int,
            Value::Float(_) => Self::Float,
            Value::String(_) => Self::String,
            Value::Vec2(_) => Self::Vector2,
            Value::Vec3(_) => Self::Vector3,
            Value::Vec4(_) => Self::Vector4,
            Value::Quat(_) => Self::Quat,
            Value::Color(_) => Self::Color,
            Value::NodePath(_) => Self::NodePath,
            Value::ResourceRef(_) | Value::ExtResource(_) => Self::Resource,
            Value::Array(_) => Self::List,
            Value::Nil | Value::Table(_) => Self::String,
        }
    }
}

impl fmt::Display for FieldType {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

impl Serialize for FieldType {
    fn serialize<S>(&self, serializer: S) -> Result<S::Ok, S::Error>
    where
        S: serde::Serializer,
    {
        serializer.serialize_str(self.as_str())
    }
}

impl<'de> Deserialize<'de> for FieldType {
    fn deserialize<D>(deserializer: D) -> Result<Self, D::Error>
    where
        D: serde::Deserializer<'de>,
    {
        let s = String::deserialize(deserializer)?;
        Ok(Self::from_type_name(&s))
    }
}

/// Converts a `mercury_mtext::Value` into the JSON representation used by `EngineSchemaJson()`
/// (`mercury/introspection/variant_json.cc`).
pub fn mtext_value_to_json(value: &Value) -> serde_json::Value {
    match value {
        Value::Nil => serde_json::Value::Null,
        Value::Bool(b) => serde_json::Value::Bool(*b),
        Value::Int(i) => serde_json::json!(*i),
        Value::Float(f) => serde_json::json!(*f),
        Value::String(s) => serde_json::Value::String(s.clone()),
        Value::Vec2(v) => serde_json::json!([v.x, v.y]),
        Value::Vec3(v) => serde_json::json!([v.x, v.y, v.z]),
        Value::Vec4(v) => serde_json::json!([v.x, v.y, v.z, v.w]),
        Value::Quat(q) => serde_json::json!([q.x, q.y, q.z, q.w]),
        Value::Color(c) => serde_json::json!([c.r, c.g, c.b, c.a]),
        Value::NodePath(p) => serde_json::json!({ "path": p }),
        Value::ExtResource(id) => serde_json::json!({ "ext": id }),
        Value::ResourceRef(p) => serde_json::json!({ "res": p }),
        Value::Array(items) => {
            serde_json::Value::Array(items.iter().map(mtext_value_to_json).collect())
        }
        Value::Table(map) => {
            let mut obj = serde_json::Map::new();
            for (k, v) in map {
                obj.insert(k.clone(), mtext_value_to_json(v));
            }
            serde_json::Value::Object(obj)
        }
    }
}

/// Converts a JSON default value back into a typed `mercury_mtext::Value` using the field type.
pub fn json_to_mtext_value(json: &serde_json::Value, field_type: &FieldType) -> Value {
    match (field_type, json) {
        (_, serde_json::Value::Null) => Value::Nil,
        (FieldType::Bool, serde_json::Value::Bool(b)) => Value::Bool(*b),
        (FieldType::Int, serde_json::Value::Number(n)) => {
            if let Some(i) = n.as_i64() {
                Value::Int(i)
            } else if let Some(f) = n.as_f64() {
                Value::Int(f.round() as i64)
            } else {
                Value::Int(0)
            }
        }
        (FieldType::Float, serde_json::Value::Number(n)) => {
            Value::Float(n.as_f64().unwrap_or(0.0))
        }
        (FieldType::String | FieldType::Enum, serde_json::Value::String(s)) => {
            Value::String(s.clone())
        }
        (FieldType::Vector2, serde_json::Value::Array(a)) if a.len() == 2 => {
            let x = a[0].as_f64().unwrap_or(0.0) as f32;
            let y = a[1].as_f64().unwrap_or(0.0) as f32;
            Value::Vec2(Vec2::new(x, y))
        }
        (FieldType::Vector3, serde_json::Value::Array(a)) if a.len() == 3 => {
            let x = a[0].as_f64().unwrap_or(0.0) as f32;
            let y = a[1].as_f64().unwrap_or(0.0) as f32;
            let z = a[2].as_f64().unwrap_or(0.0) as f32;
            Value::Vec3(Vec3::new(x, y, z))
        }
        (FieldType::Vector4, serde_json::Value::Array(a)) if a.len() == 4 => {
            let x = a[0].as_f64().unwrap_or(0.0) as f32;
            let y = a[1].as_f64().unwrap_or(0.0) as f32;
            let z = a[2].as_f64().unwrap_or(0.0) as f32;
            let w = a[3].as_f64().unwrap_or(0.0) as f32;
            Value::Vec4(Vec4::new(x, y, z, w))
        }
        (FieldType::Quat, serde_json::Value::Array(a)) if a.len() == 4 => {
            let x = a[0].as_f64().unwrap_or(0.0) as f32;
            let y = a[1].as_f64().unwrap_or(0.0) as f32;
            let z = a[2].as_f64().unwrap_or(0.0) as f32;
            let w = a[3].as_f64().unwrap_or(1.0) as f32;
            Value::Quat(Quat::from_xyzw(x, y, z, w))
        }
        (FieldType::Color, serde_json::Value::Array(a)) if a.len() == 3 || a.len() == 4 => {
            let r = a[0].as_f64().unwrap_or(1.0) as f32;
            let g = a[1].as_f64().unwrap_or(1.0) as f32;
            let b = a[2].as_f64().unwrap_or(1.0) as f32;
            let alpha = a.get(3).and_then(serde_json::Value::as_f64).unwrap_or(1.0) as f32;
            Value::Color(Color::new(r, g, b, alpha))
        }
        (FieldType::NodePath, serde_json::Value::Object(obj)) => Value::NodePath(
            obj.get("path")
                .and_then(serde_json::Value::as_str)
                .unwrap_or("")
                .to_owned(),
        ),
        (FieldType::Resource, serde_json::Value::Object(obj)) => {
            if let Some(res) = obj.get("res").and_then(serde_json::Value::as_str) {
                Value::ResourceRef(res.to_owned())
            } else if let Some(ext) = obj.get("ext").and_then(serde_json::Value::as_str) {
                Value::ExtResource(ext.to_owned())
            } else {
                Value::ResourceRef(String::new())
            }
        }
        (_, serde_json::Value::Bool(b)) => Value::Bool(*b),
        (_, serde_json::Value::Number(n)) => {
            if let Some(i) = n.as_i64() {
                Value::Int(i)
            } else {
                Value::Float(n.as_f64().unwrap_or(0.0))
            }
        }
        (_, serde_json::Value::String(s)) => Value::String(s.clone()),
        (_, serde_json::Value::Array(items)) => Value::Array(
            items
                .iter()
                .map(|item| json_to_mtext_value(item, &FieldType::String))
                .collect(),
        ),
        (_, serde_json::Value::Object(obj)) => {
            if let Some(p) = obj.get("path").and_then(serde_json::Value::as_str) {
                Value::NodePath(p.to_owned())
            } else if let Some(r) = obj.get("res").and_then(serde_json::Value::as_str) {
                Value::ResourceRef(r.to_owned())
            } else if let Some(e) = obj.get("ext").and_then(serde_json::Value::as_str) {
                Value::ExtResource(e.to_owned())
            } else {
                Value::Nil
            }
        }
    }
}

/// Description of one reflected field on a component or data asset.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct FieldSchema {
    pub name: String,
    #[serde(rename = "type")]
    pub field_type: FieldType,
    #[serde(default)]
    pub default: serde_json::Value,
    #[serde(default)]
    pub enum_values: Vec<String>,
    #[serde(default)]
    pub asset_type: String,
    #[serde(default)]
    pub tooltip: String,
    #[serde(default)]
    pub element: String,
    #[serde(default)]
    pub runtime_writable: bool,
    #[serde(default)]
    pub script_field_writable: bool,
}

impl FieldSchema {
    /// For `FieldType::List`, returns the parsed element [`FieldType`], if specified.
    pub fn element_type(&self) -> Option<FieldType> {
        if self.element.is_empty() {
            None
        } else {
            Some(FieldType::from_type_name(&self.element))
        }
    }

    /// Converts the JSON `default` field into a typed `mercury_mtext::Value`.
    pub fn default_as_mtext(&self) -> Value {
        json_to_mtext_value(&self.default, &self.field_type)
    }
}

/// Description of one callable method on a component.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct MethodSchema {
    pub name: String,
    #[serde(default)]
    pub signature: String,
    #[serde(default)]
    pub doc: String,
    #[serde(default)]
    pub languages: Vec<String>,
}

fn default_true() -> bool {
    true
}

/// Description of one registered component or script type.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct ComponentSchema {
    pub name: String,
    #[serde(default)]
    pub category: String,
    #[serde(default)]
    pub description: String,
    #[serde(default)]
    pub is_script: bool,
    #[serde(default = "default_true")]
    pub removable: bool,
    #[serde(default)]
    pub fields: Vec<FieldSchema>,
    #[serde(default)]
    pub methods: Vec<MethodSchema>,
    /// True when loaded from a project's `.mercury/scripts.mschema` (as opposed to engine built-ins).
    #[serde(skip)]
    pub from_schema: bool,
}

impl ComponentSchema {
    pub fn find_field(&self, name: &str) -> Option<&FieldSchema> {
        self.fields.iter().find(|f| f.name == name)
    }
}

/// Description of one registered `.masset` data asset type.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct AssetTypeSchema {
    pub name: String,
    #[serde(default)]
    pub description: String,
    #[serde(default)]
    pub fields: Vec<FieldSchema>,
    /// True when loaded from a project's `.mercury/scripts.mschema`.
    #[serde(skip)]
    pub from_schema: bool,
}

impl AssetTypeSchema {
    pub fn find_field(&self, name: &str) -> Option<&FieldSchema> {
        self.fields.iter().find(|f| f.name == name)
    }
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
struct EngineSchemaDocument {
    #[serde(default, skip_serializing_if = "Option::is_none")]
    runtime_writable_note: Option<String>,
    #[serde(default)]
    components: Vec<ComponentSchema>,
    #[serde(default)]
    asset_types: Vec<AssetTypeSchema>,
}

/// Registry of built-in engine components, asset types, and merged project script schemas.
#[derive(Debug, Clone, Default, PartialEq)]
pub struct SchemaRegistry {
    runtime_writable_note: Option<String>,
    components: Vec<ComponentSchema>,
    asset_types: Vec<AssetTypeSchema>,
}

impl SchemaRegistry {
    pub fn new() -> Self {
        Self::default()
    }

    /// Parses an engine schema JSON string (as emitted by `mercury_runtime_host --dump-engine-schema`
    /// or `Mercury::introspection::EngineSchemaJson()`).
    pub fn from_json_str(json: &str) -> Result<Self, SchemaError> {
        let doc: EngineSchemaDocument = serde_json::from_str(json)?;
        Ok(Self {
            runtime_writable_note: doc.runtime_writable_note,
            components: doc.components,
            asset_types: doc.asset_types,
        })
    }

    /// Reads and parses an engine schema JSON file from disk.
    pub fn from_json_file(path: impl AsRef<Path>) -> Result<Self, SchemaError> {
        let path = path.as_ref();
        let text = fs::read_to_string(path).map_err(|source| SchemaError::Io {
            path: path.to_path_buf(),
            source,
        })?;
        Self::from_json_str(&text)
    }

    /// Returns the default user cache directory for engine schema JSON files.
    pub fn default_cache_dir() -> PathBuf {
        #[cfg(target_os = "macos")]
        {
            if let Some(xdg) = std::env::var_os("XDG_CACHE_HOME")
                && !xdg.is_empty()
            {
                return PathBuf::from(xdg).join("mercury").join("schema_cache");
            }
            if let Some(home) = std::env::var_os("HOME")
                && !home.is_empty()
            {
                return PathBuf::from(home)
                    .join("Library")
                    .join("Caches")
                    .join("Mercury")
                    .join("schema_cache");
            }
        }
        #[cfg(target_os = "windows")]
        {
            if let Some(local) = std::env::var_os("LOCALAPPDATA")
                && !local.is_empty()
            {
                return PathBuf::from(local)
                    .join("Mercury")
                    .join("Cache")
                    .join("schema_cache");
            }
        }
        #[cfg(all(not(target_os = "macos"), not(target_os = "windows")))]
        {
            if let Some(xdg) = std::env::var_os("XDG_CACHE_HOME")
                && !xdg.is_empty()
            {
                return PathBuf::from(xdg).join("mercury").join("schema_cache");
            }
            if let Some(home) = std::env::var_os("HOME")
                && !home.is_empty()
            {
                return PathBuf::from(home)
                    .join(".cache")
                    .join("mercury")
                    .join("schema_cache");
            }
        }
        std::env::temp_dir()
            .join("mercury-cache")
            .join("schema_cache")
    }

    /// Loads the built-in engine schema by invoking `mercury_runtime_host --dump-engine-schema`,
    /// using a disk cache keyed by `engine_version` under [`Self::default_cache_dir`].
    pub fn load_from_runtime_host(
        runtime_host_bin: impl AsRef<Path>,
        engine_version: &str,
    ) -> Result<Self, SchemaError> {
        Self::load_from_runtime_host_with_cache_dir(
            runtime_host_bin,
            engine_version,
            Self::default_cache_dir(),
        )
    }

    /// Loads the built-in engine schema from `cache_dir` (keyed by `engine_version`) or invokes
    /// `runtime_host_bin --dump-engine-schema` and populates the cache atomically.
    pub fn load_from_runtime_host_with_cache_dir(
        runtime_host_bin: impl AsRef<Path>,
        engine_version: &str,
        cache_dir: impl AsRef<Path>,
    ) -> Result<Self, SchemaError> {
        let cache_key = sanitize_cache_key(engine_version);
        let cache_path = cache_dir.as_ref().join(format!("engine_schema_{cache_key}.json"));

        if let Ok(cached_text) = fs::read_to_string(&cache_path)
            && let Ok(registry) = Self::from_json_str(&cached_text)
        {
            return Ok(registry);
        }

        let bin = runtime_host_bin.as_ref();
        let output = Command::new(bin)
            .arg("--dump-engine-schema")
            .output()
            .map_err(|e| SchemaError::RuntimeHost {
                binary: bin.to_path_buf(),
                message: e.to_string(),
            })?;

        if !output.status.success() {
            let stderr = String::from_utf8_lossy(&output.stderr).trim().to_owned();
            return Err(SchemaError::RuntimeHost {
                binary: bin.to_path_buf(),
                message: if stderr.is_empty() {
                    format!("exited with status {}", output.status)
                } else {
                    stderr
                },
            });
        }

        let stdout = String::from_utf8(output.stdout).map_err(|e| SchemaError::RuntimeHost {
            binary: bin.to_path_buf(),
            message: format!("non-UTF-8 schema output: {e}"),
        })?;

        let registry = Self::from_json_str(&stdout)?;

        // Best-effort atomic cache write; never fail schema loading if cache dir is read-only.
        let _ = write_file_atomic(&cache_path, stdout.as_bytes());

        Ok(registry)
    }

    /// Serializes this registry back into the `EngineSchemaJson()` JSON format.
    pub fn to_json(&self) -> Result<String, SchemaError> {
        let doc = EngineSchemaDocument {
            runtime_writable_note: self.runtime_writable_note.clone(),
            components: self.components().into_iter().cloned().collect(),
            asset_types: self.asset_types.clone(),
        };
        Ok(serde_json::to_string_pretty(&doc)?)
    }

    /// Registers or replaces a component schema by name.
    pub fn register_component(&mut self, info: ComponentSchema) {
        if let Some(existing) = self.components.iter_mut().find(|c| c.name == info.name) {
            *existing = info;
        } else {
            self.components.push(info);
        }
    }

    /// Registers or replaces an asset type schema by name.
    pub fn register_asset_type(&mut self, info: AssetTypeSchema) {
        if let Some(existing) = self.asset_types.iter_mut().find(|a| a.name == info.name) {
            *existing = info;
        } else {
            self.asset_types.push(info);
        }
    }

    pub fn find_component(&self, name: &str) -> Option<&ComponentSchema> {
        self.components.iter().find(|c| c.name == name)
    }

    pub fn find_asset_type(&self, name: &str) -> Option<&AssetTypeSchema> {
        self.asset_types.iter().find(|a| a.name == name)
    }

    /// Returns all components sorted built-ins first (by category then name), then scripts by name.
    /// Mirrors `Mercury::TypeRegistry::Components()`.
    pub fn components(&self) -> Vec<&ComponentSchema> {
        let mut list: Vec<&ComponentSchema> = self.components.iter().collect();
        list.sort_by(|a, b| {
            a.is_script
                .cmp(&b.is_script)
                .then_with(|| a.category.cmp(&b.category))
                .then_with(|| a.name.cmp(&b.name))
        });
        list
    }

    pub fn asset_types(&self) -> Vec<&AssetTypeSchema> {
        self.asset_types.iter().collect()
    }

    /// Returns `true` if any script components or game/schema asset types are registered.
    pub fn knows_scripts(&self) -> bool {
        self.components.iter().any(|c| c.is_script || c.from_schema)
            || self.asset_types.iter().any(|a| a.from_schema)
    }

    /// Removes entries previously merged from `.mercury/scripts.mschema`.
    pub fn clear_schema_scripts(&mut self) {
        self.components.retain(|c| !c.from_schema);
        self.asset_types.retain(|a| !a.from_schema);
    }

    /// Parses and merges `<project_dir>/.mercury/scripts.mschema` if present (non-symlink regular file).
    ///
    /// Returns `Ok(true)` if the file existed and was merged, `Ok(false)` if not present.
    pub fn merge_project_schema(&mut self, project_dir: impl AsRef<Path>) -> Result<bool, SchemaError> {
        let cache_dir = project_dir.as_ref().join(".mercury");
        let schema_path = cache_dir.join("scripts.mschema");
        let Ok(cache_meta) = fs::symlink_metadata(&cache_dir) else {
            return Ok(false);
        };
        if !cache_meta.file_type().is_dir() || cache_meta.file_type().is_symlink() {
            return Ok(false);
        }
        let Ok(schema_meta) = fs::symlink_metadata(&schema_path) else {
            return Ok(false);
        };
        if !schema_meta.file_type().is_file() || schema_meta.file_type().is_symlink() {
            return Ok(false);
        }
        self.merge_scripts_mschema(&schema_path)?;
        Ok(true)
    }

    /// Reads and merges a `.mschema` file into this registry.
    pub fn merge_scripts_mschema(&mut self, path: impl AsRef<Path>) -> Result<(), SchemaError> {
        let path = path.as_ref();
        let text = fs::read_to_string(path).map_err(|source| SchemaError::Io {
            path: path.to_path_buf(),
            source,
        })?;
        self.merge_scripts_mschema_str(&text)
    }

    /// Parses and merges `scripts.mschema` TOML format 2 text into this registry, matching
    /// `Mercury::TypeRegistry::LoadSchema` (`mercury/scripting/type_registry.cc`).
    pub fn merge_scripts_mschema_str(&mut self, source: &str) -> Result<(), SchemaError> {
        let document = mercury_mtext::parse(source)?;
        self.clear_schema_scripts();

        // First pass: [[script]] declarations.
        for section in &document.sections {
            if section.tag != "script" {
                continue;
            }
            let name = section.attributes.get_string("name", "");
            if name.is_empty() {
                continue;
            }
            // Built-in / already compiled components win over schema entries.
            if self
                .find_component(&name)
                .is_some_and(|existing| !existing.from_schema)
            {
                continue;
            }
            self.register_component(ComponentSchema {
                name,
                category: "Scripts".to_owned(),
                description: section.attributes.get_string("description", ""),
                is_script: true,
                removable: true,
                fields: Vec::new(),
                methods: Vec::new(),
                from_schema: true,
            });
        }

        // Second pass: [[field]] entries in file order.
        for section in &document.sections {
            if section.tag != "field" {
                continue;
            }
            let script = section.attributes.get_string("script", "");
            let Some(comp) = self
                .components
                .iter_mut()
                .find(|c| c.name == script && c.from_schema)
            else {
                continue;
            };
            let name = section.attributes.get_string("name", "");
            let default_mtext = section
                .properties
                .get("default")
                .cloned()
                .unwrap_or(Value::Nil);
            let mut field_type = FieldType::from_mtext_value(&default_mtext);
            if default_mtext.is_nil()
                && let Some(explicit_type) = section.properties.get("type").and_then(Value::as_str)
            {
                field_type = FieldType::from_type_name(explicit_type);
            }

            let mut enum_values = Vec::new();
            if let Some(values) = section.properties.get("enum") {
                field_type = FieldType::Enum;
                if let Some(array) = values.as_array() {
                    for v in array {
                        if let Some(s) = v.as_str() {
                            enum_values.push(s.to_owned());
                        }
                    }
                }
            }

            let asset_type = section.properties.get_string("asset_type", "");
            let tooltip = section.properties.get_string("tooltip", "");

            if section.properties.get_bool("event", false) {
                field_type = FieldType::Event;
            }

            let mut element = String::new();
            if let Some(elem_val) = section.properties.get("element") {
                field_type = FieldType::List;
                let elem_name = elem_val.as_str().unwrap_or("");
                if matches!(
                    elem_name,
                    "bool"
                        | "int"
                        | "float"
                        | "string"
                        | "Vector2"
                        | "Vector3"
                        | "Color"
                        | "NodePath"
                        | "Resource"
                ) {
                    element = elem_name.to_owned();
                }
            }

            comp.fields.push(FieldSchema {
                name,
                field_type,
                default: mtext_value_to_json(&default_mtext),
                enum_values,
                asset_type,
                tooltip,
                element,
                runtime_writable: false,
                script_field_writable: false,
            });
        }

        // Third pass: [[method]] and [[asset]] sections.
        for section in &document.sections {
            if section.tag == "method" {
                let script = section.attributes.get_string("script", "");
                let Some(comp) = self
                    .components
                    .iter_mut()
                    .find(|c| c.name == script && c.from_schema)
                else {
                    continue;
                };
                let name = section.attributes.get_string("name", "");
                let arg = section.attributes.get_string("arg", "");
                let signature = if arg.is_empty() {
                    format!("void {name}()")
                } else {
                    format!("void {name}({arg})")
                };
                comp.methods.push(MethodSchema {
                    name,
                    signature,
                    doc: "Callable from an Event field saved in the map".to_owned(),
                    languages: vec!["cpp".to_owned()],
                });
            } else if section.tag == "asset" {
                let name = section.attributes.get_string("name", "");
                if name.is_empty() {
                    continue;
                }
                if self
                    .find_asset_type(&name)
                    .is_some_and(|existing| !existing.from_schema)
                {
                    continue;
                }
                let description = section.attributes.get_string("description", "");
                let mut fields = Vec::new();
                for prop in &section.properties {
                    let field_type = FieldType::from_mtext_value(&prop.value);
                    fields.push(FieldSchema {
                        name: prop.key.clone(),
                        field_type,
                        default: mtext_value_to_json(&prop.value),
                        enum_values: Vec::new(),
                        asset_type: String::new(),
                        tooltip: String::new(),
                        element: String::new(),
                        runtime_writable: false,
                        script_field_writable: false,
                    });
                }
                self.register_asset_type(AssetTypeSchema {
                    name,
                    description,
                    fields,
                    from_schema: true,
                });
            }
        }

        Ok(())
    }
}

fn sanitize_cache_key(version: &str) -> String {
    let sanitized: String = version
        .chars()
        .map(|c| {
            if c.is_ascii_alphanumeric() || c == '.' || c == '-' || c == '_' {
                c
            } else {
                '_'
            }
        })
        .collect();
    if sanitized.is_empty() {
        "unknown".to_owned()
    } else {
        sanitized
    }
}

fn write_file_atomic(path: &Path, data: &[u8]) -> std::io::Result<()> {
    if let Some(parent) = path.parent()
        && !parent.as_os_str().is_empty()
    {
        fs::create_dir_all(parent)?;
    }
    let stamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let name = path.file_name().and_then(|n| n.to_str()).unwrap_or("cache");
    let tmp = path
        .parent()
        .unwrap_or_else(|| Path::new("."))
        .join(format!(".{name}.{}.{stamp}.tmp", std::process::id()));
    let res = (|| -> std::io::Result<()> {
        let mut f = fs::File::create(&tmp)?;
        f.write_all(data)?;
        f.sync_all()?;
        Ok(())
    })();
    if let Err(err) = res {
        let _ = fs::remove_file(&tmp);
        return Err(err);
    }
    if let Err(err) = fs::rename(&tmp, path) {
        let _ = fs::remove_file(&tmp);
        return Err(err);
    }
    Ok(())
}
