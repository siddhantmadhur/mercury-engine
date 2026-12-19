// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! `.uxml` parser (`roxmltree`) -> `CookedVisualTree` (`"MUIX"`) FlatBuffers cooker.

use std::collections::BTreeSet;
use std::path::Path;

use flatbuffers::FlatBufferBuilder;
use mercury_fbs::{
    CookedUxmlAttribute, CookedUxmlAttributeArgs, CookedUxmlBinding, CookedUxmlBindingArgs,
    CookedUxmlNode, CookedUxmlNodeArgs, CookedUxmlOverride, CookedUxmlOverrideArgs,
    CookedUxmlTemplateRef, CookedUxmlTemplateRefArgs, CookedVisualTree, CookedVisualTreeArgs,
    UxmlBindingMode, cooked_visual_tree_buffer_has_identifier, finish_cooked_visual_tree_buffer,
    root_as_cooked_visual_tree,
};
use roxmltree::{Document, Node};

use crate::error::{CookError, Result};
use crate::fbs_util::make_resource_ref;
use crate::tier2::uss::{
    TypedDeclaration, build_typed_declarations, parse_inline_style_typed, resolve_relative_path,
};

fn type_name_of(tag_name: &str) -> &str {
    // Strip XML namespace prefix if present, then dotted prefix ("UnityEngine.UIElements.Button" -> "Button").
    let local = match tag_name.rfind(':') {
        Some(idx) => &tag_name[idx + 1..],
        None => tag_name,
    };
    match local.rfind('.') {
        Some(idx) => &local[idx + 1..],
        None => local,
    }
}

fn parse_binding_mode(s: &str) -> UxmlBindingMode {
    match s {
        "TwoWay" => UxmlBindingMode::TwoWay,
        "ToSource" => UxmlBindingMode::ToSource,
        "ToTargetOnce" => UxmlBindingMode::ToTargetOnce,
        _ => UxmlBindingMode::ToTarget,
    }
}

struct ParsedBinding {
    property: String,
    data_source_path: String,
    mode: UxmlBindingMode,
}

struct ParsedOverride {
    element_name: String,
    attributes: Vec<(String, String)>,
}

struct ParsedUxmlNode {
    parent_idx: i32,
    type_name: String,
    attributes: Vec<(String, String)>,
    style_sheets: Vec<String>,
    inline_style: Vec<TypedDeclaration>,
    bindings: Vec<ParsedBinding>,
    overrides: Vec<ParsedOverride>,
    line: i32,
}

struct ParsedTemplate {
    name: String,
    src: String,
}

/// Output of cooking a `.uxml` file.
#[derive(Debug, Clone)]
pub struct CookedVisualTreeOutput {
    pub bytes: Vec<u8>,
    pub node_count: usize,
    /// Referenced stylesheets and templates (`res://...`).
    pub dependencies: Vec<String>,
}

fn parse_element_preorder(
    doc: &Document<'_>,
    elem: Node<'_, '_>,
    parent_idx: i32,
    base_res_path: &str,
    nodes: &mut Vec<ParsedUxmlNode>,
    deps: &mut BTreeSet<String>,
) {
    let my_idx = nodes.len() as i32;
    let line = doc.text_pos_at(elem.range().start).row as i32;
    let type_name = type_name_of(elem.tag_name().name()).to_owned();

    let mut attributes = Vec::new();
    let mut inline_style = Vec::new();
    for attr in elem.attributes() {
        let name = attr.name().to_owned();
        let value = attr.value().to_owned();
        if name == "style" {
            inline_style = parse_inline_style_typed(&value, base_res_path);
        }
        attributes.push((name, value));
    }

    let mut style_sheets = Vec::new();
    let mut bindings = Vec::new();
    let mut overrides = Vec::new();
    let mut child_elements = Vec::new();

    for child in elem.children().filter(Node::is_element) {
        let child_type = type_name_of(child.tag_name().name());
        match child_type {
            "Style" => {
                if let Some(src) = child.attribute("src").or_else(|| child.attribute("path")) {
                    let resolved = resolve_relative_path(base_res_path, src);
                    if !resolved.is_empty() {
                        deps.insert(resolved.clone());
                        style_sheets.push(resolved);
                    }
                }
            }
            "Bindings" => {
                for b in child.children().filter(Node::is_element) {
                    let property = b.attribute("property").unwrap_or("").to_owned();
                    if property.is_empty() {
                        continue;
                    }
                    let data_source_path =
                        b.attribute("data-source-path").unwrap_or("").to_owned();
                    let mode = b
                        .attribute("binding-mode")
                        .map(parse_binding_mode)
                        .unwrap_or(UxmlBindingMode::ToTarget);
                    bindings.push(ParsedBinding {
                        property,
                        data_source_path,
                        mode,
                    });
                }
            }
            "AttributeOverrides" => {
                let mut element_name = String::new();
                let mut ov_attrs = Vec::new();
                for attr in child.attributes() {
                    if attr.name() == "element-name" {
                        element_name = attr.value().to_owned();
                    } else {
                        ov_attrs.push((attr.name().to_owned(), attr.value().to_owned()));
                    }
                }
                overrides.push(ParsedOverride {
                    element_name,
                    attributes: ov_attrs,
                });
            }
            _ => child_elements.push(child),
        }
    }

    nodes.push(ParsedUxmlNode {
        parent_idx,
        type_name,
        attributes,
        style_sheets,
        inline_style,
        bindings,
        overrides,
        line,
    });

    for child in child_elements {
        parse_element_preorder(doc, child, my_idx, base_res_path, nodes, deps);
    }
}

/// Cooks a `.uxml` source string into a verified `CookedVisualTree` (`"MUIX"`) FlatBuffers binary.
pub fn cook_uxml(
    source: &str,
    res_path: &str,
    source_path: &Path,
) -> Result<CookedVisualTreeOutput> {
    let doc = Document::parse(source).map_err(|e| CookError::UxmlParse {
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;

    let root_elem = doc.root_element();
    if type_name_of(root_elem.tag_name().name()) != "UXML" {
        return Err(CookError::UxmlParse {
            path: source_path.to_path_buf(),
            message: format!(
                "root element must be <ui:UXML>, found <{}>",
                root_elem.tag_name().name()
            ),
        });
    }

    let mut templates = Vec::new();
    let mut nodes: Vec<ParsedUxmlNode> = Vec::new();
    let mut deps: BTreeSet<String> = BTreeSet::new();

    let root_line = doc.text_pos_at(root_elem.range().start).row as i32;
    let mut root_attrs = Vec::new();
    let mut root_inline_style = Vec::new();
    for attr in root_elem.attributes() {
        let name = attr.name().to_owned();
        let value = attr.value().to_owned();
        if name == "style" {
            root_inline_style = parse_inline_style_typed(&value, res_path);
        }
        root_attrs.push((name, value));
    }

    let mut root_sheets = Vec::new();
    let mut root_children = Vec::new();
    for child in root_elem.children().filter(Node::is_element) {
        let child_type = type_name_of(child.tag_name().name());
        match child_type {
            "Style" => {
                if let Some(src) = child.attribute("src").or_else(|| child.attribute("path")) {
                    let resolved = resolve_relative_path(res_path, src);
                    if !resolved.is_empty() {
                        deps.insert(resolved.clone());
                        root_sheets.push(resolved);
                    }
                }
            }
            "Template" => {
                let name = child.attribute("name").unwrap_or("").to_owned();
                let raw_src = child
                    .attribute("src")
                    .or_else(|| child.attribute("path"))
                    .unwrap_or("");
                let src = resolve_relative_path(res_path, raw_src);
                if !src.is_empty() {
                    deps.insert(src.clone());
                }
                templates.push(ParsedTemplate { name, src });
            }
            _ => root_children.push(child),
        }
    }

    // nodes[0] is root "UXML" with parent_idx = -1
    nodes.push(ParsedUxmlNode {
        parent_idx: -1,
        type_name: "UXML".to_owned(),
        attributes: root_attrs,
        style_sheets: root_sheets,
        inline_style: root_inline_style,
        bindings: Vec::new(),
        overrides: Vec::new(),
        line: root_line,
    });

    for child in root_children {
        parse_element_preorder(&doc, child, 0, res_path, &mut nodes, &mut deps);
    }

    // Build FlatBuffers
    let mut fbb = FlatBufferBuilder::with_capacity(2048);
    let source_ref = make_resource_ref(&mut fbb, res_path);

    let templates_vec = (!templates.is_empty()).then(|| {
        let mut v = Vec::with_capacity(templates.len());
        for t in &templates {
            let name = fbb.create_string(&t.name);
            let src = make_resource_ref(&mut fbb, &t.src);
            v.push(CookedUxmlTemplateRef::create(
                &mut fbb,
                &CookedUxmlTemplateRefArgs {
                    name: Some(name),
                    src,
                },
            ));
        }
        fbb.create_vector(&v)
    });

    let mut fbs_nodes = Vec::with_capacity(nodes.len());
    for n in &nodes {
        let type_name = fbb.create_string(&n.type_name);
        let attributes = (!n.attributes.is_empty()).then(|| {
            let mut v = Vec::with_capacity(n.attributes.len());
            for (k, val) in &n.attributes {
                let ko = fbb.create_string(k);
                let vo = fbb.create_string(val);
                v.push(CookedUxmlAttribute::create(
                    &mut fbb,
                    &CookedUxmlAttributeArgs {
                        name: Some(ko),
                        value: Some(vo),
                    },
                ));
            }
            fbb.create_vector(&v)
        });
        let style_sheets = (!n.style_sheets.is_empty()).then(|| {
            let v: Vec<_> = n
                .style_sheets
                .iter()
                .filter_map(|s| make_resource_ref(&mut fbb, s))
                .collect();
            fbb.create_vector(&v)
        });
        let inline_style = (!n.inline_style.is_empty()).then(|| {
            let v = build_typed_declarations(&mut fbb, &n.inline_style);
            fbb.create_vector(&v)
        });
        let bindings = (!n.bindings.is_empty()).then(|| {
            let mut v = Vec::with_capacity(n.bindings.len());
            for b in &n.bindings {
                let prop = fbb.create_string(&b.property);
                let dsp = fbb.create_string(&b.data_source_path);
                v.push(CookedUxmlBinding::create(
                    &mut fbb,
                    &CookedUxmlBindingArgs {
                        property: Some(prop),
                        data_source_path: Some(dsp),
                        mode: b.mode,
                    },
                ));
            }
            fbb.create_vector(&v)
        });
        let overrides = (!n.overrides.is_empty()).then(|| {
            let mut v = Vec::with_capacity(n.overrides.len());
            for o in &n.overrides {
                let ename = fbb.create_string(&o.element_name);
                let oattrs = (!o.attributes.is_empty()).then(|| {
                    let mut av = Vec::with_capacity(o.attributes.len());
                    for (k, val) in &o.attributes {
                        let ko = fbb.create_string(k);
                        let vo = fbb.create_string(val);
                        av.push(CookedUxmlAttribute::create(
                            &mut fbb,
                            &CookedUxmlAttributeArgs {
                                name: Some(ko),
                                value: Some(vo),
                            },
                        ));
                    }
                    fbb.create_vector(&av)
                });
                v.push(CookedUxmlOverride::create(
                    &mut fbb,
                    &CookedUxmlOverrideArgs {
                        element_name: Some(ename),
                        attributes: oattrs,
                    },
                ));
            }
            fbb.create_vector(&v)
        });

        fbs_nodes.push(CookedUxmlNode::create(
            &mut fbb,
            &CookedUxmlNodeArgs {
                parent_idx: n.parent_idx,
                type_name: Some(type_name),
                attributes,
                style_sheets,
                inline_style,
                bindings,
                overrides,
                line: n.line,
            },
        ));
    }
    let nodes_vec = fbb.create_vector(&fbs_nodes);

    let root = CookedVisualTree::create(
        &mut fbb,
        &CookedVisualTreeArgs {
            format_version: 1,
            source: source_ref,
            templates: templates_vec,
            nodes: Some(nodes_vec),
        },
    );
    finish_cooked_visual_tree_buffer(&mut fbb, root);
    let bytes = fbb.finished_data().to_vec();

    if !cooked_visual_tree_buffer_has_identifier(&bytes) {
        return Err(CookError::FlatBufferVerify {
            kind: "uxml",
            path: source_path.to_path_buf(),
            message: "missing MUIX file identifier".to_owned(),
        });
    }
    root_as_cooked_visual_tree(&bytes).map_err(|e| CookError::FlatBufferVerify {
        kind: "uxml",
        path: source_path.to_path_buf(),
        message: e.to_string(),
    })?;

    Ok(CookedVisualTreeOutput {
        bytes,
        node_count: nodes.len(),
        dependencies: deps.into_iter().collect(),
    })
}
