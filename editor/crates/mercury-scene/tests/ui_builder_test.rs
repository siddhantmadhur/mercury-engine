// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! 1:1 port of `tests/ui_builder_test.cc` plus comprehensive tests for `.uxml`/`.uss`
//! round-trip, extract-to-class, undo/redo coalescing, layout rect hit-testing &
//! 8-point resize handle overlay math, in-memory FlatBuffers cooking (`"MUIX"` / `"MUSS"`),
//! and `me_ui_get_state_json` snapshot compatibility.

use std::fs;
use std::path::PathBuf;

use mercury_fbs as fbs;
use mercury_scene::ui_builder::{
    BindingMode, CanvasHandle, ElementLayoutRect, PSEUDO_HOVER, SelectionKind, StylePropertyId,
    UiBuilder, UiBuilderSelection, UiDocument, UiRect, UssDocument, UxmlBindingDesc,
    encode_path_csv, is_container_type, parse_path_csv, validate_selector_list,
};
use tempfile::TempDir;

struct TempUiProject {
    _dir: TempDir,
    root: PathBuf,
}

impl TempUiProject {
    fn new() -> Self {
        let dir = TempDir::new().expect("tempdir");
        let root = dir.path().to_path_buf();
        fs::create_dir_all(root.join("ui")).expect("create ui dir");
        let proj = Self { _dir: dir, root };
        proj.write_text(
            "ui/test.uxml",
            "<ui:UXML xmlns:ui=\"Mercury.UI\">\n\
               <Style src=\"test.uss\" />\n\
               <ui:VisualElement name=\"panel\" style=\"position: absolute; left: 100px; top: 80px; width: 200px; height: 120px;\">\n\
                 <ui:Label name=\"title\" text=\"Hello\" />\n\
                 <ui:Button name=\"ok\" text=\"OK\" />\n\
               </ui:VisualElement>\n\
               <ui:Label name=\"footer\" text=\"Footer\" />\n\
             </ui:UXML>\n",
        );
        proj.write_text(
            "ui/test.uss",
            ".a { color: white; }\n.b { font-size: 18px; }\n",
        );
        proj
    }

    fn write_text(&self, rel: &str, text: &str) {
        let p = self.root.join(rel);
        if let Some(parent) = p.parent() {
            fs::create_dir_all(parent).expect("mkdir");
        }
        fs::write(p, text).expect("write");
    }

    fn open_builder(&self) -> UiBuilder {
        let mut ub = UiBuilder::new();
        ub.set_project_root(Some(self.root.clone()));
        assert!(ub.open("res://ui/test.uxml"));
        ub
    }
}

fn assert_near(actual: f32, expected: f32, eps: f32) {
    assert!(
        (actual - expected).abs() <= eps,
        "expected {actual} to be within {eps} of {expected}"
    );
}

// ============================================================================
// 1:1 Port of tests/ui_builder_test.cc
// ============================================================================

#[test]
fn cursor_anchored_zoom_and_bidirectional_pan() {
    let fx = TempUiProject::new();
    let mut ub = fx.open_builder();

    let viewport = [800.0, 600.0];
    ub.set_zoom(1.0);
    ub.set_pan([30.0, -20.0]);

    let cursor = [220.0, 150.0];
    let origin_before = ub.compute_canvas_origin(viewport);
    let doc_before = ub.screen_to_canvas(cursor, origin_before);

    ub.on_canvas_wheel(2.0, 0.0, true, Some(cursor), Some(viewport));
    let origin_after = ub.compute_canvas_origin(viewport);
    let doc_after = ub.screen_to_canvas(cursor, origin_after);

    assert!(ub.zoom() > 1.0);
    assert_near(doc_after[0], doc_before[0], 1.5);
    assert_near(doc_after[1], doc_before[1], 1.5);

    // Bidirectional scroll pan
    let pan_before = ub.pan();
    ub.on_canvas_wheel(-1.0, 2.0, false, None, None);
    assert_near(ub.pan()[1], pan_before[1] - 40.0, 1e-3);
    assert_near(ub.pan()[0], pan_before[0] + 80.0, 1e-3);

    // ScreenToCanvas / CanvasToScreen round-trip
    let pt = [345.0, 210.0];
    let o = ub.compute_canvas_origin(viewport);
    let back = ub.canvas_to_screen(ub.screen_to_canvas(pt, o), o);
    assert_near(back[0], pt[0], 1e-3);
    assert_near(back[1], pt[1], 1e-3);
}

#[test]
fn undo_to_saved_state_clears_dirty_and_guards_document_style_edits() {
    let fx = TempUiProject::new();
    let mut ub = fx.open_builder();
    assert!(!ub.is_dirty());

    // Editing style with Document selected must be a no-op (no undo/dirty).
    ub.select(UiBuilderSelection::document());
    ub.set_style_selected("width", "100px", false);
    assert!(!ub.is_dirty());
    assert!(!ub.can_undo());

    // Edit element attribute -> dirty, undo -> clean, redo -> dirty.
    ub.select(UiBuilderSelection::element(vec![0, 0]));
    assert!(ub.selected_node().is_some());
    ub.set_attribute(&[0, 0], "text", "Updated", "", false);
    assert!(ub.is_dirty());
    assert!(ub.can_undo());

    ub.undo();
    assert!(!ub.is_dirty());
    assert!(ub.can_redo());

    ub.redo();
    assert!(ub.is_dirty());
}

#[test]
fn hierarchy_move_node_sibling_and_edge_cases() {
    let fx = TempUiProject::new();
    let mut ub = fx.open_builder();

    // Root move and no-op moves must not mark dirty or push undo.
    ub.move_node(&[], &[0], 0);
    ub.move_node(&[0], &[], 0);
    ub.move_node(&[0], &[], 1);
    assert!(!ub.is_dirty());
    assert!(!ub.can_undo());

    // Move footer (index 1 at root) up to index 0.
    ub.move_sibling(&[1], -1);
    assert!(ub.is_dirty());
    assert_eq!(ub.node_at(&[0]).unwrap().name(), "footer");
    assert_eq!(ub.node_at(&[1]).unwrap().name(), "panel");

    // Delete empty element path must be a safe no-op.
    ub.select(UiBuilderSelection::element(vec![]));
    let root_count = ub.doc().unwrap().root.children.len();
    ub.delete_selected();
    assert_eq!(ub.doc().unwrap().root.children.len(), root_count);

    assert!(is_container_type("VisualElement"));
    assert!(is_container_type("ScrollView"));
    assert!(!is_container_type("Label"));
    assert!(!is_container_type("Button"));
}

#[test]
fn delete_rule_shifts_selection_and_duplicate_selected_handles_rules() {
    let fx = TempUiProject::new();
    let mut ub = fx.open_builder();
    assert_eq!(ub.sheets().len(), 1);
    assert_eq!(ub.sheets()[0].sheet.rules.len(), 2);

    // Select rule 1 (.b), delete rule 0 (.a) -> selection shifts to rule 0 (.b).
    ub.select(UiBuilderSelection::selector(0, 1));
    ub.delete_rule(0, 0);
    assert_eq!(ub.current_selection().kind, SelectionKind::Selector);
    assert_eq!(ub.current_selection().rule, 0);
    assert_eq!(ub.selected_rule().unwrap().selector_text(), ".b");

    // DuplicateSelected duplicates the selected rule.
    ub.duplicate_selected();
    assert_eq!(ub.sheets()[0].sheet.rules.len(), 2);
    assert_eq!(ub.current_selection().rule, 1);
}

#[test]
fn preview_hides_overlays_and_resize_clamps_to_non_negative() {
    let fx = TempUiProject::new();
    let mut ub = fx.open_builder();
    ub.set_zoom(1.0);
    ub.set_pan([0.0, 0.0]);
    ub.update_layout_from_styles();

    let viewport = [1280.0, 720.0];
    let origin = ub.compute_canvas_origin(viewport);

    // Select absolute panel [0]
    ub.select(UiBuilderSelection::element(vec![0]));
    let batch = ub.render_canvas_overlay(origin);
    assert!(batch.rect_count() > 0);
    assert!(batch.text_count() > 0);
    assert_eq!(batch.texts(), vec!["200 × 120"]);

    // Preview mode hides all editor overlays and handles.
    ub.set_preview_mode(true);
    let preview_batch = ub.render_canvas_overlay(origin);
    assert_eq!(preview_batch.rect_count(), 0);
    assert_eq!(preview_batch.rect_filled_count(), 0);
    assert_eq!(preview_batch.text_count(), 0);
    assert_eq!(ub.hit_test_handle([300.0, 200.0], origin), CanvasHandle::None);
    ub.set_preview_mode(false);

    // Drag bottom-right corner far left/up -> width/height clamped to 0px, never negative.
    let panel_rect = ub.layout_rect_for(&[0]).unwrap().world_bound;
    let corner = ub.canvas_to_screen([panel_rect.x_max(), panel_rect.y_max()], origin);
    assert_eq!(ub.hit_test_handle(corner, origin), CanvasHandle::Corner);
    assert_eq!(
        ub.hit_test_handle(ub.canvas_to_screen([panel_rect.x, panel_rect.y], origin), origin),
        CanvasHandle::TopLeft
    );

    ub.on_canvas_mouse_down(corner, origin, 0, false);
    ub.on_canvas_mouse_drag([corner[0] - 500.0, corner[1] - 500.0], [-500.0, -500.0]);
    ub.on_canvas_mouse_up();

    let decls = ub.selected_node().unwrap().inline_declarations();
    for d in &decls {
        if d.property == "width" || d.property == "height" {
            assert_eq!(d.value, "0px");
        }
    }

    // Test double-click cycle picking through nested elements.
    ub.undo();
    ub.update_layout_from_styles();
    let title_rect = ub.layout_rect_for(&[0, 0]).unwrap().world_bound;
    let center = ub.canvas_to_screen(
        [
            title_rect.x + title_rect.width * 0.5,
            title_rect.y + title_rect.height * 0.5,
        ],
        origin,
    );
    ub.select(UiBuilderSelection::element(vec![0, 0]));
    ub.on_canvas_double_click(center, origin);
    assert_eq!(ub.current_selection().element, vec![0]);
}

// ============================================================================
// Additional Pure-Rust Authoring, Round-Trip, Overlay & FlatBuffers Tests
// ============================================================================

#[test]
fn uxml_round_trip_preserves_templates_bindings_overrides_and_escaping() {
    let xml = r#"<ui:UXML xmlns:ui="Mercury.UI">
    <Style src="hud.uss"/>
    <ui:Template name="Row" src="row.uxml"/>
    <ui:VisualElement name="top-bar" class="bar primary" style="height: 40px; padding: 4px 8px;">
        <ui:Label name="score" text="Score &lt;100&gt; &amp; &quot;OK&quot;">
            <Bindings>
                <ui:DataBinding property="text" data-source-path="player.score" binding-mode="TwoWay"/>
            </Bindings>
        </ui:Label>
        <ui:Instance template="Row">
            <ui:AttributeOverrides element-name="title" text="Row 1"/>
        </ui:Instance>
    </ui:VisualElement>
</ui:UXML>
"#;
    let (doc1, errs1) = UiDocument::parse(xml, "res://ui/hud.uxml");
    assert!(errs1.is_empty(), "parse errors: {errs1:?}");
    assert_eq!(doc1.root.style_sheets, vec!["hud.uss"]);
    assert_eq!(doc1.templates.len(), 1);
    assert_eq!(doc1.templates[0].name, "Row");
    assert_eq!(doc1.templates[0].src, "row.uxml");

    let top = &doc1.root.children[0];
    assert_eq!(top.node_type, "VisualElement");
    assert_eq!(top.name(), "top-bar");
    assert_eq!(top.classes(), vec!["bar", "primary"]);
    assert_eq!(
        top.children[0].find_attribute("text"),
        Some("Score <100> & \"OK\"")
    );
    assert_eq!(top.children[0].bindings.len(), 1);
    assert_eq!(top.children[0].bindings[0].mode, BindingMode::TwoWay);
    assert_eq!(top.children[1].node_type, "Instance");
    assert_eq!(top.children[1].overrides.len(), 1);
    assert_eq!(top.children[1].overrides[0].element_name, "title");

    let written = doc1.write();
    let (doc2, errs2) = UiDocument::parse(&written, "res://ui/hud.uxml");
    assert!(errs2.is_empty(), "reparse errors: {errs2:?}");
    assert_eq!(doc2.write(), written);
    assert_eq!(doc2.templates, doc1.templates);
    assert_eq!(doc2.root.style_sheets, doc1.root.style_sheets);
    assert_eq!(doc2.root.children.len(), doc1.root.children.len());
}

#[test]
fn uss_round_trip_selectors_variables_shorthands_and_validation() {
    let uss = r#"@import url("common.uss");

/* Theme tokens */
:root {
    --accent: #ffcc33;
}

.hud-label {
    font-size: 24px !important;
    color: var(--accent, #ffffff);
    margin: 4px 8px;
}

#score > Label.title:hover {
    scale: 1.1 1.1;
    transition: scale 0.2s ease-out;
}
"#;
    let (sheet1, errs) = UssDocument::parse(uss, "res://ui/hud.uss");
    assert!(errs.is_empty(), "uss errors: {errs:?}");
    assert_eq!(sheet1.imports, vec!["res://ui/common.uss"]);
    assert_eq!(sheet1.rules.len(), 3);
    assert_eq!(sheet1.rules[0].selector_text(), ":root");
    assert_eq!(
        sheet1.rules[1].find("font-size").unwrap().value,
        "24px",
        "!important should be stripped"
    );
    assert_eq!(sheet1.rules[2].selectors[0].parts.len(), 2);
    assert_eq!(sheet1.rules[2].selectors[0].parts[1].pseudo, PSEUDO_HOVER);
    // Specificity: #score (10000) + .title (100) + :hover (100) + Label (1) = 10201
    assert_eq!(sheet1.rules[2].selectors[0].specificity, 10201);

    let canonical = sheet1.write();
    let (sheet2, errs2) = UssDocument::parse(&canonical, "res://ui/hud.uss");
    assert!(errs2.is_empty(), "roundtrip uss errors: {errs2:?}");
    assert_eq!(sheet2.write(), canonical);

    // Selector validation rejects invalid syntax
    assert!(validate_selector_list(".foo, #bar > Label:hover").is_ok());
    assert!(validate_selector_list("").is_err());
    assert!(validate_selector_list(".foo::before").is_err());
    assert!(validate_selector_list("[attr=val]").is_err());
    assert!(validate_selector_list(".foo >").is_err());
    assert!(validate_selector_list("Label:unknown").is_err());
}

#[test]
fn extract_inline_styles_to_class_and_undo_redo() {
    let fx = TempUiProject::new();
    let mut ub = fx.open_builder();

    // Select panel [0] which has inline styles
    ub.select(UiBuilderSelection::element(vec![0]));
    assert!(!ub.selected_node().unwrap().inline_declarations().is_empty());
    assert!(ub.extract_selected_to_class(".hero-panel"));

    // Inline style attribute removed, class added, rule created in active sheet
    let panel = ub.node_at(&[0]).unwrap();
    assert!(panel.find_attribute("style").is_none());
    assert_eq!(panel.find_attribute("class"), Some("hero-panel"));

    let rule = ub.sheets()[0].sheet.find_rule(".hero-panel").unwrap();
    assert_eq!(rule.find("position").unwrap().value, "absolute");
    assert_eq!(rule.find("width").unwrap().value, "200px");
    assert_eq!(rule.find("height").unwrap().value, "120px");
    assert!(ub.sheets()[0].dirty);
    assert!(ub.is_dirty());

    // Undo restores inline styles and removes the extracted rule cleanly
    ub.undo();
    assert!(!ub.is_dirty());
    assert!(ub.node_at(&[0]).unwrap().find_attribute("style").is_some());
    assert!(ub.node_at(&[0]).unwrap().find_attribute("class").is_none());
    assert!(ub.sheets()[0].sheet.find_rule(".hero-panel").is_none());

    // Redo re-applies extraction
    ub.redo();
    assert!(ub.is_dirty());
    assert!(ub.sheets()[0].sheet.find_rule(".hero-panel").is_some());

    // Save writes both .uxml and .uss cleanly and clears dirty
    assert!(ub.save());
    assert!(!ub.is_dirty());
    let saved_uss = fs::read_to_string(fx.root.join("ui/test.uss")).unwrap();
    assert!(saved_uss.contains(".hero-panel"));
}

#[test]
fn wrap_unwrap_duplicate_bindings_and_sheet_management() {
    let fx = TempUiProject::new();
    let mut ub = fx.open_builder();

    // Wrap footer [1] in VisualElement
    ub.wrap_in_visual_element(&[1]);
    assert_eq!(ub.node_at(&[1]).unwrap().node_type, "VisualElement");
    assert_eq!(ub.node_at(&[1, 0]).unwrap().name(), "footer");

    // Unwrap [1] restores footer to root [1]
    ub.unwrap_element(&[1]);
    assert_eq!(ub.node_at(&[1]).unwrap().name(), "footer");

    // Duplicate element appends -copy to name
    ub.select(UiBuilderSelection::element(vec![1]));
    ub.duplicate_selected();
    assert_eq!(ub.node_at(&[2]).unwrap().name(), "footer-copy");

    // Add, update, remove binding
    ub.add_binding(&[2]);
    assert_eq!(ub.node_at(&[2]).unwrap().bindings.len(), 1);
    assert_eq!(ub.node_at(&[2]).unwrap().bindings[0].property, "text");
    ub.update_binding(
        &[2],
        0,
        UxmlBindingDesc {
            property: "text".into(),
            data_source_path: "hud.footer".into(),
            mode: BindingMode::ToTargetOnce,
        },
        false,
    );
    assert_eq!(
        ub.node_at(&[2]).unwrap().bindings[0].data_source_path,
        "hud.footer"
    );
    ub.remove_binding(&[2], 0);
    assert!(ub.node_at(&[2]).unwrap().bindings.is_empty());

    // Create new sheet next to doc & add rule & rename & custom variables
    let new_idx = ub.create_new_sheet_next_to_doc();
    assert_eq!(new_idx, 1);
    assert_eq!(ub.sheets()[1].src, "test2.uss");
    assert!(ub.add_rule_to_active_sheet(".badge").is_ok());
    assert!(ub.rename_rule(1, 0, ".badge, .pill"));
    assert_eq!(ub.sheets()[1].sheet.rules[0].selector_text(), ".badge, .pill");
    assert!(ub.add_variable(1, 0, "--pad"));
    ub.set_variable(1, 0, "--pad", "12px", false);
    assert_eq!(
        ub.sheets()[1].sheet.rules[0].find("--pad").unwrap().value,
        "12px"
    );
    ub.remove_variable(1, 0, 0);
    assert!(ub.sheets()[1].sheet.rules[0].find("--pad").is_none());

    // Smart add element while a leaf (Label) is selected inserts sibling instead of child
    ub.select(UiBuilderSelection::element(vec![0, 0])); // title (Label)
    ub.add_element_smart("Button", "");
    assert_eq!(ub.current_selection().element, vec![0, 1]);
    assert_eq!(ub.node_at(&[0, 1]).unwrap().node_type, "Button");
}

#[test]
fn layout_rect_hit_testing_8_point_handles_and_drag_resize_math() {
    let mut ub = UiBuilder::new();
    ub.open_from_memory(
        "res://ui/canvas.uxml",
        "<ui:UXML xmlns:ui=\"Mercury.UI\">\n\
           <ui:VisualElement name=\"abs\" style=\"position: absolute; left: 50px; top: 40px; width: 200px; height: 100px;\"/>\n\
           <ui:VisualElement name=\"rel\" style=\"width: 150px; height: 60px;\"/>\n\
           <ui:VisualElement name=\"hidden\" style=\"display: none;\"/>\n\
         </ui:UXML>\n",
        &[],
    );
    ub.set_zoom(1.0);
    ub.set_pan([0.0, 0.0]);

    // Inject layout rects as received from mercury_runtime_host (LoadCookedUi)
    let mut abs_rect = ElementLayoutRect::from_bounds(vec![0], UiRect::new(50.0, 40.0, 200.0, 100.0), true);
    abs_rect.margins = [4.0, 4.0, 4.0, 4.0];
    abs_rect.content_rect = UiRect::new(8.0, 8.0, 184.0, 84.0);
    let rel_rect = ElementLayoutRect::from_bounds(vec![1], UiRect::new(0.0, 200.0, 150.0, 60.0), false);
    let mut hidden_rect = ElementLayoutRect::from_bounds(vec![2], UiRect::new(50.0, 40.0, 200.0, 100.0), true);
    hidden_rect.display_none = true;
    ub.set_layout_rects(vec![abs_rect, rel_rect, hidden_rect]);

    // Hit-test skips display_none elements and picks visible ones accurately
    assert_eq!(ub.hit_test_element(100.0, 90.0), Some(vec![0]));
    assert_eq!(ub.hit_test_element(75.0, 230.0), Some(vec![1]));
    assert_eq!(ub.hit_test_element(600.0, 600.0), None);

    let origin = ub.compute_canvas_origin([1280.0, 720.0]);

    // Absolute element gets all 8 resize handles + margin/padding strips + size pill
    ub.select(UiBuilderSelection::element(vec![0]));
    let geom_abs = ub.compute_overlay_handles(origin).unwrap();
    assert_eq!(geom_abs.handles.len(), 8);
    assert_eq!(geom_abs.margin_rects.len(), 4);
    assert_eq!(geom_abs.padding_rects.len(), 4);
    assert_eq!(geom_abs.size_pill.unwrap().text, "200 × 100");

    // Verify all 8 handles hit-test accurately
    for h in &geom_abs.handles {
        assert_eq!(ub.hit_test_handle(h.center, origin), h.handle);
    }
    // Interior of absolute box hits Move
    let interior = ub.canvas_to_screen([150.0, 90.0], origin);
    assert_eq!(ub.hit_test_handle(interior, origin), CanvasHandle::Move);

    // Drag TopLeft handle by (+30, +20) -> left=80px, top=60px, width=170px, height=80px in ONE undo step
    let tl = ub.canvas_to_screen([50.0, 40.0], origin);
    ub.on_canvas_mouse_down(tl, origin, 0, false);
    assert_eq!(ub.active_drag_handle(), CanvasHandle::TopLeft);
    ub.on_canvas_mouse_drag([tl[0] + 15.0, tl[1] + 10.0], [15.0, 10.0]);
    ub.on_canvas_mouse_drag([tl[0] + 30.0, tl[1] + 20.0], [15.0, 10.0]);
    ub.on_canvas_mouse_up();
    assert!(!ub.is_dragging_canvas());

    let decls = ub.node_at(&[0]).unwrap().inline_declarations();
    let get = |k: &str| decls.iter().find(|d| d.property == k).unwrap().value.as_str();
    assert_eq!(get("left"), "80px");
    assert_eq!(get("top"), "60px");
    assert_eq!(get("width"), "170px");
    assert_eq!(get("height"), "80px");

    // Entire multi-frame drag coalesced into a single undo step
    ub.undo();
    assert!(!ub.is_dirty());
    let orig_decls = ub.node_at(&[0]).unwrap().inline_declarations();
    assert_eq!(
        orig_decls.iter().find(|d| d.property == "left").unwrap().value,
        "50px"
    );

    // Relative element gets only 3 handles (Corner, Right, Bottom) and NO Move handle
    ub.select(UiBuilderSelection::element(vec![1]));
    let geom_rel = ub.compute_overlay_handles(origin).unwrap();
    assert_eq!(geom_rel.handles.len(), 3);
    let rel_center = ub.canvas_to_screen([75.0, 230.0], origin);
    assert_eq!(ub.hit_test_handle(rel_center, origin), CanvasHandle::None);
}

#[test]
fn in_memory_cooked_flatbuffers_muix_and_muss_verification() {
    let mut ub = UiBuilder::new();
    ub.open_from_memory(
        "res://ui/hud.uxml",
        r#"<ui:UXML xmlns:ui="Mercury.UI">
    <Style src="hud.uss"/>
    <ui:Template name="Item" src="item.uxml"/>
    <ui:VisualElement name="root-box" class="hud" style="width: 320px; margin: 10px 20px; background-color: #336699;">
        <ui:Label name="score" text="Score: 42">
            <Bindings>
                <ui:DataBinding property="text" data-source-path="score" binding-mode="TwoWay"/>
            </Bindings>
        </ui:Label>
        <ui:Instance template="Item">
            <ui:AttributeOverrides element-name="label" text="Override"/>
        </ui:Instance>
    </ui:VisualElement>
</ui:UXML>
"#,
        &[(
            "hud.uss",
            r#"@import url("base.uss");
:root { --accent: #ff8800; }
.hud > Label#score:hover {
    height: 40px;
    color: var(--accent, white);
    opacity: 0.75;
}
"#,
        )],
    );

    let bundle = ub.cook_in_memory().expect("bundle");
    assert_eq!(bundle.uxml_path, "res://ui/hud.uxml");
    assert_eq!(bundle.sheets.len(), 1);
    assert_eq!(bundle.sheets[0].0, "res://ui/hud.uss");

    // 1. Verify CookedVisualTree ("MUIX")
    assert!(fbs::cooked_visual_tree_buffer_has_identifier(&bundle.uxml_bytes));
    let tree = fbs::root_as_cooked_visual_tree(&bundle.uxml_bytes).expect("valid CookedVisualTree");
    assert_eq!(tree.format_version(), 1);
    assert_eq!(tree.source().unwrap().debug_path(), Some("res://ui/hud.uxml"));
    assert_eq!(
        tree.source().unwrap().path_hash(),
        fbs::fnv1a_64(b"res://ui/hud.uxml")
    );

    let templates = tree.templates().unwrap();
    assert_eq!(templates.len(), 1);
    assert_eq!(templates.get(0).name(), Some("Item"));
    assert_eq!(
        templates.get(0).src().unwrap().debug_path(),
        Some("res://ui/item.uxml")
    );

    // Pre-order nodes: 0=UXML, 1=VisualElement(parent=0), 2=Label(parent=1), 3=Instance(parent=1)
    let nodes = tree.nodes().unwrap();
    assert_eq!(nodes.len(), 4);
    assert_eq!(nodes.get(0).parent_idx(), -1);
    assert_eq!(nodes.get(0).type_name(), Some("UXML"));
    assert_eq!(
        nodes.get(0).style_sheets().unwrap().get(0).debug_path(),
        Some("res://ui/hud.uss")
    );

    let n1 = nodes.get(1);
    assert_eq!(n1.parent_idx(), 0);
    assert_eq!(n1.type_name(), Some("VisualElement"));
    // inline_style has width + 4 expanded margin sides + background-color = 6 typed decls
    let inline = n1.inline_style().unwrap();
    assert_eq!(inline.len(), 6);
    assert_eq!(inline.get(0).property_id(), fbs::StylePropertyId::Width);
    assert_eq!(
        inline
            .get(0)
            .value_as_style_length_value()
            .unwrap()
            .v()
            .unwrap()
            .value(),
        320.0
    );

    let n2 = nodes.get(2);
    assert_eq!(n2.parent_idx(), 1);
    assert_eq!(n2.type_name(), Some("Label"));
    let bindings = n2.bindings().unwrap();
    assert_eq!(bindings.len(), 1);
    assert_eq!(bindings.get(0).property(), Some("text"));
    assert_eq!(bindings.get(0).data_source_path(), Some("score"));
    assert_eq!(bindings.get(0).mode(), fbs::UxmlBindingMode::TwoWay);

    let n3 = nodes.get(3);
    assert_eq!(n3.parent_idx(), 1);
    assert_eq!(n3.type_name(), Some("Instance"));
    let ovs = n3.overrides().unwrap();
    assert_eq!(ovs.len(), 1);
    assert_eq!(ovs.get(0).element_name(), Some("label"));

    // 2. Verify CookedStyleSheet ("MUSS")
    let uss_bytes = &bundle.sheets[0].1;
    assert!(fbs::cooked_style_sheet_buffer_has_identifier(uss_bytes));
    let sheet = fbs::root_as_cooked_style_sheet(uss_bytes).expect("valid CookedStyleSheet");
    assert_eq!(sheet.format_version(), 1);
    assert_eq!(sheet.source().unwrap().debug_path(), Some("res://ui/hud.uss"));
    assert_eq!(
        sheet.imports().unwrap().get(0).debug_path(),
        Some("res://ui/base.uss")
    );

    let rules = sheet.rules().unwrap();
    assert_eq!(rules.len(), 2);

    // Rule 0: :root { --accent: #ff8800; } -> var_declarations
    let r0 = rules.get(0);
    let r0_vars = r0.var_declarations().unwrap();
    assert_eq!(r0_vars.len(), 1);
    assert_eq!(r0_vars.get(0).property(), Some("--accent"));
    assert_eq!(r0_vars.get(0).raw_value(), Some("#ff8800"));

    // Rule 1: .hud > Label#score:hover
    let r1 = rules.get(1);
    let sel = r1.selectors().unwrap().get(0);
    assert_eq!(sel.parts().unwrap().len(), 2);
    assert_eq!(
        sel.combinators().unwrap().get(0),
        fbs::SelectorCombinator::Child
    );
    assert_eq!(sel.parts().unwrap().get(1).pseudo(), PSEUDO_HOVER);

    // Typed decls: height (40px), opacity (0.75)
    let typed = r1.declarations().unwrap();
    assert_eq!(typed.len(), 2);
    assert_eq!(typed.get(0).property_id(), fbs::StylePropertyId::Height);
    assert_eq!(
        typed
            .get(0)
            .value_as_style_length_value()
            .unwrap()
            .v()
            .unwrap()
            .value(),
        40.0
    );
    assert_eq!(typed.get(1).property_id(), fbs::StylePropertyId::Opacity);
    assert_near(
        typed.get(1).value_as_style_float_value().unwrap().v(),
        0.75,
        1e-5,
    );

    // Var decl: color: var(--accent, white) with flattened DFS tokens
    let r1_vars = r1.var_declarations().unwrap();
    assert_eq!(r1_vars.len(), 1);
    assert_eq!(r1_vars.get(0).property(), Some("color"));
    let vtoks = r1_vars.get(0).tokens().unwrap();
    assert_eq!(vtoks.get(0).kind(), fbs::StyleTokenKind::Function);
    assert_eq!(vtoks.get(0).text(), Some("var"));
    assert_eq!(vtoks.get(0).depth(), 0);
    assert_eq!(vtoks.get(1).text(), Some("--accent"));
    assert_eq!(vtoks.get(1).depth(), 1);
}

#[test]
fn state_json_matches_me_ui_get_state_json_schema() {
    let fx = TempUiProject::new();
    let mut ub = UiBuilder::new();
    ub.set_project_root(Some(fx.root.clone()));

    // Closed state snapshot
    let closed = ub.state_json();
    assert_eq!(closed["open"], false);
    assert_eq!(closed["uxml_files"], serde_json::json!(["res://ui/test.uxml"]));
    assert_eq!(closed["uss_files"], serde_json::json!(["res://ui/test.uss"]));
    assert!(closed["library"].as_array().unwrap().len() >= 15);

    // Open document and select element [0] (panel)
    assert!(ub.open("res://ui/test.uxml"));
    ub.set_class_list(&[0], &["a"]);
    ub.select(UiBuilderSelection::element(vec![0]));

    let open_elem = ub.state_json();
    assert_eq!(open_elem["open"], true);
    assert_eq!(open_elem["path"], "res://ui/test.uxml");
    assert_eq!(open_elem["canvas_w"], 1280);
    assert_eq!(open_elem["canvas_h"], 720);
    assert_eq!(open_elem["selection"]["kind"], "element");
    assert_eq!(open_elem["selection"]["element_path"], "0");
    assert_eq!(open_elem["selected_type"], "VisualElement");
    assert_eq!(open_elem["selected_name"], "panel");
    assert_eq!(open_elem["selected_classes"], "a");
    assert_eq!(open_elem["can_wrap"], true);
    assert_eq!(open_elem["can_unwrap"], true);
    assert_eq!(open_elem["can_duplicate"], true);
    assert_eq!(open_elem["can_delete"], true);
    assert_eq!(open_elem["selected_inline_count"], 5);

    // Matching rule .a should appear in matching_rules
    let mrules = open_elem["matching_rules"].as_array().unwrap();
    assert_eq!(mrules.len(), 1);
    assert_eq!(mrules[0]["selector"], ".a");
    assert_eq!(mrules[0]["sheet_file"], "test.uss");
    assert_eq!(mrules[0]["sheet_index"], 0);

    // All 11 style groups should be populated
    let groups = open_elem["style_groups"].as_array().unwrap();
    assert_eq!(groups.len(), 11);
    let size_grp = groups.iter().find(|g| g["name"] == "Size").unwrap();
    let width_prop = size_grp["properties"]
        .as_array()
        .unwrap()
        .iter()
        .find(|p| p["name"] == "width")
        .unwrap();
    assert_eq!(width_prop["is_set"], true);
    assert_eq!(width_prop["value"], "200px");
    assert_eq!(width_prop["kind"], "length");

    // Hierarchy flattened properly with CSV paths
    let hier = open_elem["hierarchy"].as_array().unwrap();
    assert_eq!(hier.len(), 4);
    assert_eq!(hier[0]["path"], "0");
    assert_eq!(hier[0]["is_absolute"], true);
    assert_eq!(hier[1]["path"], "0,0");
    assert_eq!(hier[1]["depth"], 1);
    assert_eq!(hier[2]["path"], "0,1");
    assert_eq!(hier[3]["path"], "1");

    // Path CSV helpers round-trip
    assert_eq!(encode_path_csv(&[0, 2, 1]), "0,2,1");
    assert_eq!(parse_path_csv("0,2,1"), vec![0, 2, 1]);
    assert!(parse_path_csv("").is_empty());

    // Verify all 74 StylePropertyIds are distinct and named
    assert_eq!(StylePropertyId::ALL.len(), 74);
    for (i, pid) in StylePropertyId::ALL.iter().enumerate() {
        assert_eq!(pid.index(), i);
        assert_eq!(StylePropertyId::from_uss_name(pid.name()), Some(*pid));
    }

    // Selector selection snapshot populates selected_selector, selected_variables & style_groups
    assert!(ub.add_variable(0, 0, "--accent"));
    ub.set_variable(0, 0, "--accent", "#ffcc00", false);
    ub.select(UiBuilderSelection::selector(0, 0));
    let sel_rule_json = ub.state_json();
    assert_eq!(sel_rule_json["selection"]["kind"], "selector");
    assert_eq!(sel_rule_json["selected_selector"], ".a");
    assert_eq!(sel_rule_json["can_duplicate"], true);
    assert_eq!(sel_rule_json["can_delete"], true);
    assert_eq!(sel_rule_json["can_wrap"], false);
    let vars = sel_rule_json["selected_variables"].as_array().unwrap();
    assert_eq!(vars.len(), 1);
    assert_eq!(vars[0]["property"], "--accent");
    assert_eq!(vars[0]["value"], "#ffcc00");
    assert_eq!(sel_rule_json["style_groups"].as_array().unwrap().len(), 11);
}

#[test]
fn drop_controls_templates_shorthand_unset_move_drag_and_revert() {
    let fx = TempUiProject::new();
    fx.write_text(
        "ui/components/row.uxml",
        "<ui:UXML xmlns:ui=\"Mercury.UI\"><ui:Label text=\"Row\"/></ui:UXML>\n",
    );
    let mut ub = fx.open_builder();
    ub.set_zoom(1.0);
    ub.set_pan([0.0, 0.0]);
    ub.update_layout_from_styles();
    let origin = ub.compute_canvas_origin([1280.0, 720.0]);

    // Drop a Label onto panel container [0] -> inserted as child of panel
    let panel_pt = ub.canvas_to_screen([150.0, 140.0], origin);
    ub.drop_new_type_at_point("ProgressBar", panel_pt, origin);
    assert_eq!(ub.current_selection().element, vec![0, 2]);
    assert_eq!(ub.node_at(&[0, 2]).unwrap().node_type, "ProgressBar");
    assert_eq!(ub.node_at(&[0, 2]).unwrap().find_attribute("title"), Some("Progress"));

    // Drop a template onto panel -> adds relative <ui:Template> and <ui:Instance>
    ub.drop_template_at_point("res://ui/components/row.uxml", panel_pt, origin);
    assert_eq!(ub.doc().unwrap().templates.len(), 1);
    assert_eq!(ub.doc().unwrap().templates[0].name, "row");
    assert_eq!(ub.doc().unwrap().templates[0].src, "components/row.uxml");
    assert_eq!(ub.node_at(&[0, 3]).unwrap().node_type, "Instance");
    assert_eq!(ub.node_at(&[0, 3]).unwrap().node_label(), "Instance of row");

    // Shorthand unset: setting `margin: 10px` then unsetting `margin-top` removes the shorthand
    ub.select(UiBuilderSelection::element(vec![0]));
    ub.set_style_selected("margin", "10px", false);
    assert!(ub
        .selected_node()
        .unwrap()
        .inline_declarations()
        .iter()
        .any(|d| d.property == "margin"));
    ub.unset_style_selected("margin-top");
    assert!(!ub
        .selected_node()
        .unwrap()
        .inline_declarations()
        .iter()
        .any(|d| d.property == "margin"));

    // Move drag on absolute panel respects 3px deadzone then updates left/top
    let inside = ub.canvas_to_screen([200.0, 150.0], origin);
    ub.on_canvas_mouse_down(inside, origin, 0, false);
    assert_eq!(ub.active_drag_handle(), CanvasHandle::Move);
    ub.on_canvas_mouse_drag([inside[0] + 1.0, inside[1] + 1.0], [1.0, 1.0]);
    assert_eq!(
        ub.node_at(&[0])
            .unwrap()
            .inline_declarations()
            .iter()
            .find(|d| d.property == "left")
            .unwrap()
            .value,
        "100px"
    );
    ub.on_canvas_mouse_drag([inside[0] + 25.0, inside[1] - 10.0], [24.0, -11.0]);
    ub.on_canvas_mouse_up();
    let decls = ub.node_at(&[0]).unwrap().inline_declarations();
    assert_eq!(
        decls.iter().find(|d| d.property == "left").unwrap().value,
        "125px"
    );
    assert_eq!(
        decls.iter().find(|d| d.property == "top").unwrap().value,
        "70px"
    );

    // Revert discards all unsaved edits and restores clean state from disk
    assert!(ub.is_dirty());
    assert!(ub.revert());
    assert!(!ub.is_dirty());
    assert_eq!(ub.node_at(&[0]).unwrap().children.len(), 2);
}

#[test]
fn extract_to_class_auto_creates_sheet_when_none_attached() {
    let mut ub = UiBuilder::new();
    ub.open_from_memory(
        "res://ui/bare.uxml",
        "<ui:UXML xmlns:ui=\"Mercury.UI\">\n\
           <ui:Label name=\"lbl\" style=\"color: #ff0000; font-size: 20px;\"/>\n\
         </ui:UXML>\n",
        &[],
    );
    assert!(ub.sheets().is_empty());
    ub.select(UiBuilderSelection::element(vec![0]));
    assert!(ub.extract_selected_to_class("alert"));
    assert_eq!(ub.sheets().len(), 1);
    assert_eq!(ub.sheets()[0].src, "bare.uss");
    assert_eq!(ub.sheets()[0].res_path, "res://ui/bare.uss");
    assert_eq!(ub.doc().unwrap().root.style_sheets, vec!["bare.uss"]);
    assert_eq!(ub.node_at(&[0]).unwrap().find_attribute("class"), Some("alert"));
    assert!(ub.node_at(&[0]).unwrap().find_attribute("style").is_none());
    let rule = ub.sheets()[0].sheet.find_rule(".alert").unwrap();
    assert_eq!(rule.find("color").unwrap().value, "#ff0000");
    assert_eq!(rule.find("font-size").unwrap().value, "20px");
}
