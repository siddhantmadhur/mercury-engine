// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Project, C++ script, asset, UI (`.uxml`/`.uss`), input actions (`.minput`), and animator
//! (`.manim`) scaffolding templates.
//!
//! Mirrors C++ `editor/templates.{h,cc}`, with the retired `cpp_editor_system` script template
//! intentionally removed (see [`ScriptKind::parse_strict`]).

use std::fs;
use std::path::{Path, PathBuf};

use mercury_mtext::{Color, Document, Value, Vec2, Vec3};
use mercury_schema::SchemaRegistry;
use serde::{Deserialize, Serialize};

use crate::fs_util::{ensure_project_content_dir, write_file_atomic};
use crate::project::{
    LATEST_PROJECT_LAYOUT_VERSION, PROJECT_EXTENSION, ProjectFile, ProjectLayout,
};
use crate::scaffold::scaffold_project;

/// The kinds of C++ script the editor can scaffold.
///
/// NOTE: `cpp_editor_system` has been retired and is intentionally omitted.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Default, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ScriptKind {
    #[default]
    CppBehaviour,
    CppSystem,
}

impl ScriptKind {
    /// Settings/config spelling, e.g. `"cpp_behaviour"`.
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::CppBehaviour => "cpp_behaviour",
            Self::CppSystem => "cpp_system",
        }
    }

    /// True if `name` refers to a retired script kind (`"cpp_editor_system"`).
    pub fn is_retired_name(name: &str) -> bool {
        name == "cpp_editor_system"
    }

    /// Strict parser that explicitly rejects retired `"cpp_editor_system"` and unknown kinds.
    pub fn parse_strict(name: &str) -> Result<Self, String> {
        match name {
            "cpp_behaviour" => Ok(Self::CppBehaviour),
            "cpp_system" => Ok(Self::CppSystem),
            "cpp_editor_system" => Err(
                "\"cpp_editor_system\" has been retired; use \"cpp_behaviour\" or \"cpp_system\""
                    .to_string(),
            ),
            other => Err(format!(
                "unknown script kind \"{other}\"; expected \"cpp_behaviour\" or \"cpp_system\""
            )),
        }
    }

    /// Lossy settings parser (unknown names, including legacy `"angel_script"` and retired
    /// `"cpp_editor_system"`, fall back to `CppBehaviour`).
    pub fn from_name_lossy(name: &str) -> Self {
        match name {
            "cpp_system" => Self::CppSystem,
            _ => Self::CppBehaviour,
        }
    }

    /// The folder this script kind lives in (`Source` for v2, `src` for v1).
    pub fn folder(self, layout: &ProjectLayout) -> &'static str {
        match self {
            Self::CppBehaviour | Self::CppSystem => layout.source_dir,
        }
    }
}

/// The `.h` and `.cc` files a C++ script is made of.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ScriptPaths {
    pub header: PathBuf,
    pub source: PathBuf,
}

/// Returns `<project_root>/<source_dir>/<snake_name>.{h,cc}`.
pub fn get_script_paths(
    project_root: &Path,
    kind: ScriptKind,
    class_name: &str,
    layout: &ProjectLayout,
) -> ScriptPaths {
    let snake = to_snake_case(class_name);
    let dir = project_root.join(kind.folder(layout));
    ScriptPaths {
        header: dir.join(format!("{snake}.h")),
        source: dir.join(format!("{snake}.cc")),
    }
}

const CPP_KEYWORDS: &[&str] = &[
    "alignas",
    "alignof",
    "and",
    "and_eq",
    "asm",
    "auto",
    "bitand",
    "bitor",
    "bool",
    "break",
    "case",
    "catch",
    "char",
    "char8_t",
    "char16_t",
    "char32_t",
    "class",
    "co_await",
    "co_return",
    "co_yield",
    "compl",
    "concept",
    "const",
    "consteval",
    "constexpr",
    "constinit",
    "const_cast",
    "continue",
    "decltype",
    "default",
    "delete",
    "do",
    "double",
    "dynamic_cast",
    "else",
    "enum",
    "explicit",
    "export",
    "extern",
    "false",
    "float",
    "for",
    "friend",
    "goto",
    "if",
    "inline",
    "int",
    "long",
    "mutable",
    "namespace",
    "new",
    "noexcept",
    "not",
    "not_eq",
    "nullptr",
    "operator",
    "or",
    "or_eq",
    "private",
    "protected",
    "public",
    "register",
    "reinterpret_cast",
    "requires",
    "return",
    "short",
    "signed",
    "sizeof",
    "static",
    "static_assert",
    "static_cast",
    "struct",
    "switch",
    "template",
    "this",
    "thread_local",
    "throw",
    "true",
    "try",
    "typedef",
    "typeid",
    "typename",
    "union",
    "unsigned",
    "using",
    "virtual",
    "void",
    "volatile",
    "wchar_t",
    "while",
    "xor",
    "xor_eq",
    "Behaviour",
    "System",
    "EditorExtension",
    "AppHook",
];

/// Validates a C++ script class name, returning `Ok(())` or a human-readable reason.
pub fn validate_script_name(name: &str) -> Result<(), String> {
    if name.is_empty() {
        return Err("enter a class name".to_string());
    }
    if name.len() > 64 {
        return Err("names are limited to 64 characters".to_string());
    }
    let first = name.as_bytes()[0];
    if !first.is_ascii_alphabetic() && first != b'_' {
        return Err("the name must start with a letter or underscore".to_string());
    }
    if !name.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_') {
        return Err("only letters, digits and underscores are allowed".to_string());
    }
    if first == b'_' {
        return Err("names may not start with an underscore".to_string());
    }
    if name.contains("__") {
        return Err("names may not contain two consecutive underscores".to_string());
    }
    for &keyword in CPP_KEYWORDS {
        if name == keyword {
            if matches!(keyword, "Behaviour" | "System" | "EditorExtension" | "AppHook") {
                return Err(format!(
                    "\"{name}\" is a Mercury base type; choose another name"
                ));
            }
            return Err(format!("\"{name}\" is a C++ keyword"));
        }
    }
    Ok(())
}

pub fn is_valid_identifier(name: &str) -> bool {
    validate_script_name(name).is_ok()
}

/// Converts a CamelCase / PascalCase identifier to `snake_case`.
pub fn to_snake_case(name: &str) -> String {
    let bytes = name.as_bytes();
    let mut out = String::with_capacity(name.len() + 4);
    for (i, &b) in bytes.iter().enumerate() {
        if b.is_ascii_uppercase() {
            let prev_lower =
                i > 0 && (bytes[i - 1].is_ascii_lowercase() || bytes[i - 1].is_ascii_digit());
            let next_lower = i + 1 < bytes.len() && bytes[i + 1].is_ascii_lowercase();
            if !out.is_empty() && !out.ends_with('_') && (prev_lower || (next_lower && i > 0)) {
                out.push('_');
            }
            out.push((b as char).to_ascii_lowercase());
        } else {
            out.push(b as char);
        }
    }
    out
}

/// Produces a valid CMake target name from a project display name.
pub fn to_target_name(name: &str) -> String {
    let mut out = String::new();
    for b in name.bytes() {
        if b.is_ascii_alphanumeric() {
            out.push((b as char).to_ascii_lowercase());
        } else if !out.is_empty() && !out.ends_with('_') {
            out.push('_');
        }
    }
    while out.ends_with('_') {
        out.pop();
    }
    if out.is_empty() || out.as_bytes()[0].is_ascii_digit() {
        out = format!("game_{out}");
    }
    out
}

fn write_text(file: &Path, text: &str) -> Result<(), String> {
    if let Some(parent) = file.parent() {
        let _ = fs::create_dir_all(parent);
    }
    write_file_atomic(file, text.as_bytes())
        .map_err(|_| format!("could not write {}", file.display()))
}

fn cpp_behaviour_header(name: &str) -> String {
    format!(
        "#pragma once\n\
         \n\
         #include <scripting/behaviour.h>\n\
         \n\
         // A C++ gameplay component. MERCURY_SCRIPT in the .cc registers it; the\n\
         // editor lists it under Add Component after the project builds.\n\
         class {name} : public Mercury::Behaviour {{\n\
          public:\n\
           void OnStart() override;\n\
           void OnFrame(double dt) override;\n\
         \n\
           // Fields the Inspector shows and the map saves (see scripting/reflection.h):\n\
           // float speed_ = 1.0f;\n\
           //\n\
           // void Reflect(Mercury::Reflector& r) override {{\n\
           //   r.Field(\"speed\", speed_).Tooltip(\"World units per second\");\n\
           // }}\n\
         }};\n"
    )
}

fn cpp_behaviour_source(name: &str, snake: &str) -> String {
    format!(
        "#include \"{snake}.h\"\n\
         \n\
         // Makes the class available to maps as [component type=\"{name}\"].\n\
         MERCURY_SCRIPT({name});\n\
         \n\
         void {name}::OnStart() {{}}\n\
         \n\
         void {name}::OnFrame(double dt) {{\n\
           (void)dt;\n\
         }}\n"
    )
}

fn cpp_system_header(name: &str) -> String {
    format!(
        "#pragma once\n\
         \n\
         #include <scripting/system.h>\n\
         \n\
         // A scene-wide subsystem: one instance per scene, created when the scene\n\
         // starts. MERCURY_SYSTEM in the .cc registers it.\n\
         class {name} : public Mercury::System {{\n\
          public:\n\
           // Network receive runs before the behaviours; network send after physics:\n\
           // Phase GetPhase() const override {{ return Phase::kPostPhysics; }}\n\
         \n\
           void OnRegister(Mercury::MapScene& scene) override;\n\
           void OnTick(Mercury::MapScene& scene, double dt) override;\n\
         }};\n"
    )
}

fn cpp_system_source(name: &str, snake: &str) -> String {
    format!(
        "#include \"{snake}.h\"\n\
         \n\
         // Makes the system available to every scene.\n\
         MERCURY_SYSTEM({name});\n\
         \n\
         void {name}::OnRegister(Mercury::MapScene& scene) {{\n\
           (void)scene;\n\
         }}\n\
         \n\
         void {name}::OnTick(Mercury::MapScene& scene, double dt) {{\n\
           (void)scene;\n\
           (void)dt;\n\
         }}\n"
    )
}

/// Writes `Source/<snake>.{h,cc}` (or `src/` for v1) for `kind`, never overwriting existing files
/// and refusing symlinked content folders. Returns the `.cc` path on success.
pub fn create_script(
    project_root: &Path,
    class_name: &str,
    kind: ScriptKind,
    layout: &ProjectLayout,
) -> Result<PathBuf, String> {
    if let Err(reason) = validate_script_name(class_name) {
        return Err(format!(
            "\"{class_name}\" is not a valid C++ class name: {reason}"
        ));
    }

    ensure_project_content_dir(project_root, kind.folder(layout))?;

    let paths = get_script_paths(project_root, kind, class_name, layout);
    for file in [&paths.header, &paths.source] {
        if fs::symlink_metadata(file).is_ok() {
            let fname = file
                .file_name()
                .map(|n| n.to_string_lossy().into_owned())
                .unwrap_or_else(|| file.display().to_string());
            return Err(format!("{fname} already exists"));
        }
    }

    let snake = to_snake_case(class_name);
    let (header, source) = match kind {
        ScriptKind::CppBehaviour => (
            cpp_behaviour_header(class_name),
            cpp_behaviour_source(class_name, &snake),
        ),
        ScriptKind::CppSystem => (
            cpp_system_header(class_name),
            cpp_system_source(class_name, &snake),
        ),
    };

    write_text(&paths.header, &header)?;
    if let Err(err) = write_text(&paths.source, &source) {
        let _ = fs::remove_file(&paths.header);
        return Err(err);
    }
    Ok(paths.source)
}

/// Generates a starter `.mmap` file (2D camera or 3D camera + sun + ground + cube).
pub fn new_map_text(root_name: &str, is_3d: bool) -> String {
    let mut doc = Document::new();
    doc.add("mmap");

    // Root node
    {
        let root = doc.add("node");
        root.attributes
            .set("name", Value::String(root_name.to_string()));
        root.attributes.set("uid", Value::Int(1));
    }
    {
        let tr = doc.add("component");
        tr.attributes.set("node", Value::String(".".to_string()));
        tr.attributes
            .set("type", Value::String("Transform".to_string()));
    }

    let mut next_uid = 2i64;
    let mut add_node =
        |doc: &mut Document, name: &str, pos: Vec3, rot: Vec3, scale: Vec3| -> String {
            let uid = next_uid;
            next_uid += 1;
            {
                let node = doc.add("node");
                node.attributes
                    .set("name", Value::String(name.to_string()));
                node.attributes
                    .set("parent", Value::String(".".to_string()));
                node.attributes.set("uid", Value::Int(uid));
            }
            {
                let tr = doc.add("component");
                tr.attributes.set("node", Value::String(name.to_string()));
                tr.attributes
                    .set("type", Value::String("Transform".to_string()));
                if pos != Vec3::ZERO {
                    tr.properties.set("position", Value::Vec3(pos));
                }
                if rot != Vec3::ZERO {
                    tr.properties.set("rotation", Value::Vec3(rot));
                }
                if scale != Vec3::ONE {
                    tr.properties.set("scale", Value::Vec3(scale));
                }
            }
            name.to_string()
        };

    if !is_3d {
        let cam_path = add_node(&mut doc, "Camera", Vec3::ZERO, Vec3::ZERO, Vec3::ONE);
        let cam = doc.add("component");
        cam.attributes.set("node", Value::String(cam_path));
        cam.attributes
            .set("type", Value::String("Camera".to_string()));
        cam.properties.set("fit_height", Value::Float(90.0));
        return mercury_mtext::write(&doc);
    }

    let cam_path = add_node(
        &mut doc,
        "Camera",
        Vec3::new(0.0, 3.0, 8.0),
        Vec3::new(-15.0, 0.0, 0.0),
        Vec3::ONE,
    );
    {
        let cam = doc.add("component");
        cam.attributes.set("node", Value::String(cam_path));
        cam.attributes
            .set("type", Value::String("Camera".to_string()));
    }

    let sun_path = add_node(
        &mut doc,
        "Sun",
        Vec3::new(0.0, 6.0, 0.0),
        Vec3::new(-50.0, -30.0, 0.0),
        Vec3::ONE,
    );
    {
        let light = doc.add("component");
        light.attributes.set("node", Value::String(sun_path));
        light
            .attributes
            .set("type", Value::String("DirectionalLight".to_string()));
    }

    let ground_path = add_node(
        &mut doc,
        "Ground",
        Vec3::ZERO,
        Vec3::ZERO,
        Vec3::new(20.0, 1.0, 20.0),
    );
    {
        let mesh = doc.add("component");
        mesh.attributes
            .set("node", Value::String(ground_path.clone()));
        mesh.attributes
            .set("type", Value::String("MeshRenderer".to_string()));
        mesh.properties
            .set("mesh", Value::String("plane".to_string()));
        mesh.properties.set(
            "color",
            Value::Color(Color::new(0.55, 0.58, 0.62, 1.0)),
        );
    }
    {
        let col = doc.add("component");
        col.attributes.set("node", Value::String(ground_path));
        col.attributes
            .set("type", Value::String("BoxCollider".to_string()));
        col.properties
            .set("size", Value::Vec3(Vec3::new(1.0, 0.01, 1.0)));
    }

    let cube_path = add_node(
        &mut doc,
        "Cube",
        Vec3::new(0.0, 0.5, 0.0),
        Vec3::ZERO,
        Vec3::ONE,
    );
    {
        let mesh = doc.add("component");
        mesh.attributes
            .set("node", Value::String(cube_path.clone()));
        mesh.attributes
            .set("type", Value::String("MeshRenderer".to_string()));
    }
    {
        let col = doc.add("component");
        col.attributes.set("node", Value::String(cube_path));
        col.attributes
            .set("type", Value::String("BoxCollider".to_string()));
    }

    mercury_mtext::write(&doc)
}

/// Creates `<parent>/<name>/` with a `.mproj`, starter `main.mmap`, `default.masset`,
/// `.gitignore`, and editor-managed `.mercury/cmake/CMakeLists.txt` + `.clangd`.
pub fn create_project(parent: &Path, name: &str, is_3d: bool) -> Result<PathBuf, String> {
    if name.is_empty()
        || name == "."
        || name == ".."
        || name.contains('/')
        || name.contains('\\')
        || name.contains('\0')
    {
        return Err("the project needs a valid folder name".to_string());
    }
    let root = parent.join(name);
    if root.exists() {
        let is_empty = fs::read_dir(&root)
            .map(|mut it| it.next().is_none())
            .unwrap_or(false);
        if !is_empty {
            return Err(format!("{} already exists and is not empty", root.display()));
        }
    }

    let layout = ProjectLayout::for_version(LATEST_PROJECT_LAYOUT_VERSION);
    for dir in [
        layout.source_dir,
        layout.extensions_dir,
        layout.maps_dir,
        layout.materials_dir,
    ] {
        fs::create_dir_all(root.join(dir))
            .map_err(|_| format!("could not create {}", root.display()))?;
    }

    let mproj = root.join(format!("{}{PROJECT_EXTENSION}", to_target_name(name)));
    let project = ProjectFile::create(&mproj, name, LATEST_PROJECT_LAYOUT_VERSION);
    project
        .save()
        .map_err(|_| format!("could not write {}", mproj.display()))?;

    write_text(
        &root.join(".gitignore"),
        "# Build output and editor caches\n\
         .mercury/\n\
         .clangd\n\
         compile_commands.json\n",
    )?;
    scaffold_project(&project);

    write_text(
        &root.join(layout.maps_dir).join("main.mmap"),
        &new_map_text(name, is_3d),
    )?;
    create_asset(
        &root.join(layout.materials_dir).join("default.masset"),
        "Material",
        None,
    )
    .map_err(|_| "could not write the default material".to_string())?;

    Ok(mproj)
}

/// Writes a starter `.uxml` UI document with a root `VisualElement`.
pub fn create_uxml(file: &Path) -> Result<(), String> {
    write_text(
        file,
        "<ui:UXML xmlns:ui=\"Mercury.UI\">\n\
         \x20   <ui:VisualElement name=\"root\" style=\"flex-grow: 1;\" />\n\
         </ui:UXML>\n",
    )
}

/// Writes a starter `.uss` stylesheet.
pub fn create_uss(file: &Path) -> Result<(), String> {
    write_text(file, "/* Style sheet for UI Toolkit (USS). */\n")
}

/// Writes a starter `.minput` Input Actions asset (Player map with Move, Look, Jump, Fire).
pub fn create_input_actions(file: &Path, layout: &ProjectLayout) -> Result<(), String> {
    let mut doc = Document::new();
    {
        let root = doc.add("minput");
        root.attributes
            .set("class", Value::String("GameInput".to_string()));
        root.attributes.set(
            "header",
            Value::String(layout.default_input_header.to_string()),
        );
    }
    {
        let map = doc.add("map");
        map.attributes
            .set("name", Value::String("Player".to_string()));
    }
    {
        let a = doc.add("action");
        a.attributes.set("map", Value::String("Player".to_string()));
        a.attributes.set("name", Value::String("Move".to_string()));
        a.attributes.set("type", Value::String("value".to_string()));
        a.attributes.set("vector2", Value::Bool(true));
        a.properties.set(
            "bindings",
            Value::Array(vec![Value::String("<Gamepad>/leftStick".to_string())]),
        );
        a.properties.set(
            "composites",
            Value::Array(vec![Value::String(
                "up=<Keyboard>/w,<Keyboard>/upArrow;down=<Keyboard>/s,<Keyboard>/downArrow;left=<Keyboard>/a,<Keyboard>/leftArrow;right=<Keyboard>/d,<Keyboard>/rightArrow".to_string(),
            )]),
        );
    }
    {
        let a = doc.add("action");
        a.attributes.set("map", Value::String("Player".to_string()));
        a.attributes.set("name", Value::String("Look".to_string()));
        a.attributes.set("type", Value::String("value".to_string()));
        a.attributes.set("vector2", Value::Bool(true));
        a.properties.set(
            "bindings",
            Value::Array(vec![
                Value::String("<Mouse>/delta".to_string()),
                Value::String("<Gamepad>/rightStick".to_string()),
            ]),
        );
    }
    {
        let a = doc.add("action");
        a.attributes.set("map", Value::String("Player".to_string()));
        a.attributes.set("name", Value::String("Jump".to_string()));
        a.properties.set(
            "bindings",
            Value::Array(vec![
                Value::String("<Keyboard>/space".to_string()),
                Value::String("<Gamepad>/buttonSouth".to_string()),
            ]),
        );
    }
    {
        let a = doc.add("action");
        a.attributes.set("map", Value::String("Player".to_string()));
        a.attributes.set("name", Value::String("Fire".to_string()));
        a.properties.set(
            "bindings",
            Value::Array(vec![
                Value::String("<Mouse>/leftButton".to_string()),
                Value::String("<Gamepad>/rightTrigger".to_string()),
            ]),
        );
    }
    write_text(file, &mercury_mtext::write(&doc))
}

/// Writes a starter `.manim` AnimatorController with a `Base` layer and an `Idle` state.
pub fn create_animator_controller(file: &Path) -> Result<(), String> {
    let mut doc = Document::new();
    doc.add("manim");
    {
        let layer = doc.add("layer");
        layer
            .attributes
            .set("name", Value::String("Base".to_string()));
        layer.properties.set("weight", Value::Float(1.0));
        layer
            .properties
            .set("default_state", Value::String("Idle".to_string()));
        layer
            .properties
            .set("entry_pos", Value::Vec2(Vec2::new(60.0, 120.0)));
        layer
            .properties
            .set("any_state_pos", Value::Vec2(Vec2::new(60.0, 260.0)));
    }
    {
        let state = doc.add("state");
        state
            .attributes
            .set("layer", Value::String("Base".to_string()));
        state
            .attributes
            .set("name", Value::String("Idle".to_string()));
        state
            .properties
            .set("editor_pos", Value::Vec2(Vec2::new(300.0, 120.0)));
    }
    write_text(file, &mercury_mtext::write(&doc))
}

/// Writes a `.masset` of `asset_type` populated with default fields from `SchemaRegistry`.
pub fn create_asset(
    file: &Path,
    asset_type: &str,
    registry: Option<&SchemaRegistry>,
) -> Result<(), String> {
    let mut doc = Document::new();
    let sec = doc.add("masset");
    sec.attributes
        .set("type", Value::String(asset_type.to_string()));
    if let Some(reg) = registry
        && let Some(info) = reg.find_asset_type(asset_type)
    {
        for field in &info.fields {
            let val = mercury_schema::json_to_mtext_value(&field.default, &field.field_type);
            sec.properties.set(field.name.clone(), val);
        }
    }
    write_text(file, &mercury_mtext::write(&doc))
}

/// Extracts a clickable project script path from a compiler diagnostic line (mirrors
/// C++ `Console::FindScriptFile`), e.g. `Source/ball.cc:42:5: error: ...` or
/// `Extensions/sub/tool.h(12,3): error: ...`.
pub fn find_script_file(line: &str) -> Option<String> {
    let prefixes = ["Source/", "Extensions/", "src/", "system/"];
    for prefix in prefixes {
        let mut search_from = 0usize;
        while let Some(rel_idx) = line[search_from..].find(prefix) {
            let start = search_from + rel_idx;
            let rest = &line[start..];
            let mut end = 0usize;
            for (idx, ch) in rest.char_indices() {
                if ch == ':' || ch == '(' || ch.is_whitespace() {
                    break;
                }
                end = idx + ch.len_utf8();
            }
            let path = &rest[..end];
            let tail = &rest[end..];
            let has_line_pos = if let Some(after_colon) = tail.strip_prefix(':') {
                after_colon
                    .bytes()
                    .next()
                    .is_some_and(|b| b.is_ascii_digit())
            } else if let Some(after_paren) = tail.strip_prefix('(') {
                after_paren
                    .bytes()
                    .next()
                    .is_some_and(|b| b.is_ascii_digit())
            } else {
                false
            };
            let is_code_ext = [
                ".cc", ".cpp", ".cxx", ".c", ".h", ".hh", ".hpp",
            ]
            .iter()
            .any(|ext| path.ends_with(ext));
            if has_line_pos && is_code_ext {
                return Some(path.to_string());
            }
            search_from = start + prefix.len();
        }
    }
    None
}
