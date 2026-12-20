// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::path::Path;

use flatbuffers::FlatBufferBuilder;
use mercury_fbs::{
    AntiAliasingMode, Color, CookedBuildSettings, CookedBuildSettingsArgs,
    CookedCrashReportingSettings, CookedCrashReportingSettingsArgs, CookedImportSettings,
    CookedImportSettingsArgs, CookedPackageSettings, CookedPackageSettingsArgs,
    CookedPhysicsSettings, CookedPhysicsSettingsArgs, CookedProject, CookedProjectArgs,
    CookedRenderSettings, CookedRenderSettingsArgs, CookedWindowSettings, CookedWindowSettingsArgs,
    FsrQuality, RenderPipeline, Vec3, cooked_project_buffer_has_identifier,
    finish_cooked_project_buffer, root_as_cooked_project,
};
use mercury_mtext::{KeySpec, PropertyList, Value, accept_misplaced_keys};

use crate::error::{CookError, Result};
use crate::fbs_util::{build_cooked_section, make_resource_ref};

const KNOWN_SECTIONS: &[(&str, KeySpec<'static>)] = &[
    (
        "project",
        KeySpec {
            tag: "project",
            attributes: &["format", "editor_version"],
            properties: &[
                "name",
                "version",
                "main_map",
                "engine_version",
                "layout_version",
            ],
            open_properties: false,
        },
    ),
    (
        "window",
        KeySpec {
            tag: "window",
            attributes: &[],
            properties: &["title", "width", "height"],
            open_properties: false,
        },
    ),
    (
        "build",
        KeySpec {
            tag: "build",
            attributes: &[],
            properties: &[
                "output",
                "target",
                "systems_target",
                "defines",
                "include_dirs",
                "libraries",
            ],
            open_properties: false,
        },
    ),
    (
        "package",
        KeySpec {
            tag: "package",
            attributes: &[],
            properties: &[
                "title",
                "publisher",
                "version",
                "bundle_id",
                "description",
                "icon",
            ],
            open_properties: false,
        },
    ),
    (
        "render",
        KeySpec {
            tag: "render",
            attributes: &[],
            properties: &[
                "renderer",
                "anti_aliasing",
                "fxaa",
                "fsr",
                "fsr_quality",
                "render_scale",
                "fsr_sharpness",
                "post_processing",
                "ssao_intensity",
                "ssao_radius",
                "ssao_samples",
                "ao_bent_normals",
                "contact_shadows",
                "ssct_enabled",
                "ssct_intensity",
                "high_quality_ao",
                "gi_enabled",
                "gi_auto_bake",
                "gi_follow_lights",
                "gi_intensity",
                "gi_sky_occlusion",
                "procedural_sky",
                "skybox_rotation",
                "fog_enabled",
                "volumetric_fog",
                "fog_distance",
                "fog_density",
                "fog_height",
                "fog_height_falloff",
                "fog_color",
                "fog_color_from_ibl",
                "fog_in_scattering_start",
                "fog_in_scattering_size",
                "screen_space_reflections",
                "reflection_distance",
                "reflection_thickness",
                "gpu_occlusion_culling",
                "soft_shadows",
                "outline_layers",
                "outline_width",
                "outline_color",
                "profile",
            ],
            open_properties: false,
        },
    ),
    (
        "physics",
        KeySpec {
            tag: "physics",
            attributes: &[],
            properties: &["gravity", "tick_rate", "queries_hit_triggers"],
            open_properties: false,
        },
    ),
    (
        "layers",
        KeySpec {
            tag: "layers",
            attributes: &[],
            properties: &["names"],
            open_properties: false,
        },
    ),
    (
        "tags",
        KeySpec {
            tag: "tags",
            attributes: &[],
            properties: &["names"],
            open_properties: false,
        },
    ),
    (
        "input",
        KeySpec {
            tag: "input",
            attributes: &[],
            properties: &["actions"],
            open_properties: false,
        },
    ),
    (
        "import",
        KeySpec {
            tag: "import",
            attributes: &[],
            properties: &["model_convention"],
            open_properties: false,
        },
    ),
    (
        "crash_reporting",
        KeySpec {
            tag: "crash_reporting",
            attributes: &[],
            properties: &["enabled", "sentry_dsn"],
            open_properties: false,
        },
    ),
];

fn spec_for(tag: &str) -> Option<&'static KeySpec<'static>> {
    KNOWN_SECTIONS
        .iter()
        .find(|(t, _)| *t == tag)
        .map(|(_, s)| s)
}

fn read_string_array(props: &PropertyList, key: &str) -> Vec<String> {
    let Some(val) = props.get(key) else {
        return Vec::new();
    };
    let Some(arr) = val.as_array() else {
        return Vec::new();
    };
    arr.iter()
        .map(|item| item.as_str().unwrap_or("").to_owned())
        .collect()
}

fn read_res_string(props: &PropertyList, key: &str) -> String {
    match props.get(key) {
        Some(Value::String(s)) => s.clone(),
        Some(Value::ResourceRef(s)) => s.clone(),
        _ => String::new(),
    }
}

fn read_color(props: &PropertyList, key: &str) -> Option<Color> {
    props
        .get(key)
        .and_then(Value::as_color)
        .map(|c| Color::new(c.r, c.g, c.b, c.a))
}

fn read_f32(props: &PropertyList, key: &str, default: f32) -> f32 {
    props.get_float(key, f64::from(default)) as f32
}

/// Cooks a `.mproj` source string into a verified `CookedProject` (`"MPRJ"`) FlatBuffers binary.
pub fn cook_project(source: &str, source_path: &Path) -> Result<Vec<u8>> {
    let mut doc = mercury_mtext::parse(source).map_err(|e| CookError::MtextParse {
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;

    if doc.find("project").is_none() {
        return Err(CookError::InvalidAsset {
            kind: "project",
            path: source_path.to_path_buf(),
            message: "missing [project] section".to_owned(),
        });
    }

    for section in &mut doc.sections {
        if let Some(spec) = spec_for(&section.tag) {
            accept_misplaced_keys(section, spec);
        }
    }

    let proj_sec = doc.find("project").unwrap();
    let format_version = proj_sec.attributes.get_int("format", 2).max(1) as u32;
    let editor_version = proj_sec.attributes.get_string("editor_version", "");
    let engine_version = proj_sec.properties.get_string("engine_version", "");
    let layout_version = proj_sec.properties.get_int("layout_version", 1) as i32;
    let name = proj_sec.properties.get_string("name", "Untitled");
    let version = proj_sec.properties.get_string("version", "dev");
    let main_map_str = read_res_string(&proj_sec.properties, "main_map");

    let mut fbb = FlatBufferBuilder::with_capacity(2048);

    // Window settings
    let window = doc.find("window").map(|sec| {
        let title_str = sec.properties.get_string("title", &name);
        let title = fbb.create_string(&title_str);
        let width = sec.properties.get_int("width", 1280) as i32;
        let height = sec.properties.get_int("height", 720) as i32;
        CookedWindowSettings::create(
            &mut fbb,
            &CookedWindowSettingsArgs {
                title: Some(title),
                width,
                height,
            },
        )
    });

    // Package settings
    let package = doc.find("package").map(|sec| {
        let title_s = sec.properties.get_string("title", "");
        let publisher_s = sec.properties.get_string("publisher", "");
        let version_s = sec.properties.get_string("version", "");
        let bundle_id_s = sec.properties.get_string("bundle_id", "");
        let description_s = sec.properties.get_string("description", "");
        let icon_s = read_res_string(&sec.properties, "icon");

        let title = (!title_s.is_empty()).then(|| fbb.create_string(&title_s));
        let publisher = (!publisher_s.is_empty()).then(|| fbb.create_string(&publisher_s));
        let version = (!version_s.is_empty()).then(|| fbb.create_string(&version_s));
        let bundle_id = (!bundle_id_s.is_empty()).then(|| fbb.create_string(&bundle_id_s));
        let description = (!description_s.is_empty()).then(|| fbb.create_string(&description_s));
        let icon = make_resource_ref(&mut fbb, &icon_s);

        CookedPackageSettings::create(
            &mut fbb,
            &CookedPackageSettingsArgs {
                title,
                publisher,
                version,
                bundle_id,
                description,
                icon,
            },
        )
    });

    // Crash reporting settings
    let crash_reporting = doc.find("crash_reporting").map(|sec| {
        let enabled = sec.properties.get_bool("enabled", false);
        let dsn_s = sec.properties.get_string("sentry_dsn", "");
        let sentry_dsn = (!dsn_s.is_empty()).then(|| fbb.create_string(&dsn_s));
        CookedCrashReportingSettings::create(
            &mut fbb,
            &CookedCrashReportingSettingsArgs {
                enabled,
                sentry_dsn,
            },
        )
    });

    // Build settings
    let build = doc.find("build").map(|sec| {
        let output_s = sec.properties.get_string("output", "");
        let target_s = sec.properties.get_string("target", "");
        let sys_target_s = sec.properties.get_string("systems_target", "");
        let defines_list = read_string_array(&sec.properties, "defines");
        let inc_list = read_string_array(&sec.properties, "include_dirs");
        let libs_list = read_string_array(&sec.properties, "libraries");

        let output = (!output_s.is_empty()).then(|| fbb.create_string(&output_s));
        let target = (!target_s.is_empty()).then(|| fbb.create_string(&target_s));
        let systems_target = (!sys_target_s.is_empty()).then(|| fbb.create_string(&sys_target_s));

        let defines = (!defines_list.is_empty()).then(|| {
            let v: Vec<_> = defines_list.iter().map(|s| fbb.create_string(s)).collect();
            fbb.create_vector(&v)
        });
        let include_dirs = (!inc_list.is_empty()).then(|| {
            let v: Vec<_> = inc_list.iter().map(|s| fbb.create_string(s)).collect();
            fbb.create_vector(&v)
        });
        let libraries = (!libs_list.is_empty()).then(|| {
            let v: Vec<_> = libs_list.iter().map(|s| fbb.create_string(s)).collect();
            fbb.create_vector(&v)
        });

        CookedBuildSettings::create(
            &mut fbb,
            &CookedBuildSettingsArgs {
                output,
                target,
                systems_target,
                defines,
                include_dirs,
                libraries,
            },
        )
    });

    // Render settings (matches mercury/project/project.cc defaults & normalization)
    let render = doc.find("render").map(|sec| {
        let p = &sec.properties;
        let renderer_str = p.get_string("renderer", "deferred").to_ascii_lowercase();
        let pipeline = if renderer_str == "forward_plus" || renderer_str == "forward+" {
            RenderPipeline::ForwardPlus
        } else {
            RenderPipeline::Deferred
        };

        let anti_aliasing = if p.has("anti_aliasing") {
            match p.get_string("anti_aliasing", "taa").to_ascii_lowercase().as_str() {
                "none" => AntiAliasingMode::None,
                "fxaa" => AntiAliasingMode::Fxaa,
                _ => AntiAliasingMode::Taa,
            }
        } else if p.has("fxaa") {
            if p.get_bool("fxaa", true) {
                AntiAliasingMode::Fxaa
            } else {
                AntiAliasingMode::None
            }
        } else {
            AntiAliasingMode::Taa
        };

        let fsr_quality = if p.get_string("fsr_quality", "ultra").eq_ignore_ascii_case("high") {
            FsrQuality::High
        } else {
            FsrQuality::Ultra
        };

        let render_scale = read_f32(p, "render_scale", 0.75).clamp(0.5, 1.0);
        let fsr_sharpness = read_f32(p, "fsr_sharpness", 0.9).clamp(0.0, 1.0);
        let fog_color = read_color(p, "fog_color");
        let outline_color = read_color(p, "outline_color");
        let profile_str = read_res_string(p, "profile");
        let profile = make_resource_ref(&mut fbb, &profile_str);

        CookedRenderSettings::create(
            &mut fbb,
            &CookedRenderSettingsArgs {
                pipeline,
                anti_aliasing,
                fsr: p.get_bool("fsr", false),
                fsr_quality,
                render_scale,
                fsr_sharpness,
                post_processing: p.get_bool("post_processing", false),
                ssao_intensity: read_f32(p, "ssao_intensity", 1.0),
                ssao_radius: read_f32(p, "ssao_radius", 0.5),
                ssao_samples: p.get_int("ssao_samples", 16) as i32,
                ao_bent_normals: p.get_bool("ao_bent_normals", false),
                contact_shadows: p.get_bool("contact_shadows", false),
                ssct_enabled: p.get_bool("ssct_enabled", false),
                ssct_intensity: read_f32(p, "ssct_intensity", 0.7),
                high_quality_ao: p.get_bool("high_quality_ao", false),
                gi_enabled: p.get_bool("gi_enabled", true),
                gi_auto_bake: p.get_bool("gi_auto_bake", true),
                gi_follow_lights: p.get_bool("gi_follow_lights", false),
                gi_intensity: read_f32(p, "gi_intensity", 1.0),
                gi_sky_occlusion: read_f32(p, "gi_sky_occlusion", 1.0),
                procedural_sky: p.get_bool("procedural_sky", false),
                skybox_rotation: read_f32(p, "skybox_rotation", 0.0),
                fog_enabled: p.get_bool("fog_enabled", false),
                volumetric_fog: p.get_bool("volumetric_fog", false),
                fog_distance: read_f32(p, "fog_distance", 25.0),
                fog_density: read_f32(p, "fog_density", 0.015),
                fog_height: read_f32(p, "fog_height", 0.0),
                fog_height_falloff: read_f32(p, "fog_height_falloff", 0.25),
                fog_color: fog_color.as_ref(),
                fog_color_from_ibl: p.get_bool("fog_color_from_ibl", true),
                fog_in_scattering_start: read_f32(p, "fog_in_scattering_start", 12.0),
                fog_in_scattering_size: read_f32(p, "fog_in_scattering_size", 24.0),
                screen_space_reflections: p.get_bool("screen_space_reflections", true),
                reflection_distance: read_f32(p, "reflection_distance", 50.0),
                reflection_thickness: read_f32(p, "reflection_thickness", 0.5),
                gpu_occlusion_culling: p.get_bool("gpu_occlusion_culling", false),
                soft_shadows: p.get_bool("soft_shadows", true),
                outline_layers: p.get_int("outline_layers", 0).max(0) as u32,
                outline_width: read_f32(p, "outline_width", 3.0),
                outline_color: outline_color.as_ref(),
                profile,
            },
        )
    });

    // Physics settings
    let physics = doc.find("physics").map(|sec| {
        let g = sec
            .properties
            .get("gravity")
            .and_then(Value::as_vec3)
            .map(|v| Vec3::new(v.x, v.y, v.z))
            .unwrap_or_else(|| Vec3::new(0.0, -9.81, 0.0));
        let raw_rate = sec.properties.get_int("tick_rate", 60);
        let tick_rate = if raw_rate > 0 && raw_rate <= 1000 {
            raw_rate as i32
        } else {
            60
        };
        let queries_hit_triggers = sec.properties.get_bool("queries_hit_triggers", true);
        CookedPhysicsSettings::create(
            &mut fbb,
            &CookedPhysicsSettingsArgs {
                gravity: Some(&g),
                tick_rate,
                queries_hit_triggers,
            },
        )
    });

    // Import settings
    let import_settings = doc.find("import").map(|sec| {
        let conv = sec.properties.get_string("model_convention", "native");
        let conv_off = fbb.create_string(&conv);
        CookedImportSettings::create(
            &mut fbb,
            &CookedImportSettingsArgs {
                model_convention: Some(conv_off),
            },
        )
    });

    // Input actions ref
    let input_actions = doc
        .find("input")
        .map(|sec| read_res_string(&sec.properties, "actions"))
        .and_then(|s| make_resource_ref(&mut fbb, &s));

    // Layers & Tags
    let layers = doc.find("layers").and_then(|sec| {
        let names = read_string_array(&sec.properties, "names");
        if names.is_empty() {
            None
        } else {
            let v: Vec<_> = names.iter().map(|s| fbb.create_string(s)).collect();
            Some(fbb.create_vector(&v))
        }
    });

    let tags = doc.find("tags").and_then(|sec| {
        let names = read_string_array(&sec.properties, "names");
        if names.is_empty() {
            None
        } else {
            let v: Vec<_> = names.iter().map(|s| fbb.create_string(s)).collect();
            Some(fbb.create_vector(&v))
        }
    });

    // Extra / unknown sections preserved verbatim
    let extra_secs: Vec<_> = doc
        .sections
        .iter()
        .filter(|sec| spec_for(&sec.tag).is_none())
        .map(|sec| build_cooked_section(&mut fbb, sec))
        .collect();
    let extra_sections = if extra_secs.is_empty() {
        None
    } else {
        Some(fbb.create_vector(&extra_secs))
    };

    let editor_version_off =
        (!editor_version.is_empty()).then(|| fbb.create_string(&editor_version));
    let engine_version_off =
        (!engine_version.is_empty()).then(|| fbb.create_string(&engine_version));
    let name_off = fbb.create_string(&name);
    let version_off = fbb.create_string(&version);
    let main_map = make_resource_ref(&mut fbb, &main_map_str);

    let root = CookedProject::create(
        &mut fbb,
        &CookedProjectArgs {
            format_version,
            editor_version: editor_version_off,
            engine_version: engine_version_off,
            layout_version,
            name: Some(name_off),
            version: Some(version_off),
            main_map,
            window,
            package,
            crash_reporting,
            build,
            render,
            physics,
            import_settings,
            input_actions,
            layers,
            tags,
            extra_sections,
        },
    );
    finish_cooked_project_buffer(&mut fbb, root);
    let bytes = fbb.finished_data().to_vec();

    if !cooked_project_buffer_has_identifier(&bytes) {
        return Err(CookError::FlatBufferVerify {
            kind: "project",
            path: source_path.to_path_buf(),
            message: "missing MPRJ file identifier".to_owned(),
        });
    }
    root_as_cooked_project(&bytes).map_err(|e| CookError::FlatBufferVerify {
        kind: "project",
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;

    Ok(bytes)
}
