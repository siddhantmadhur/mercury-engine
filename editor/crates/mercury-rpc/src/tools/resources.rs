// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Resources (`__resources/list`, `__resources/read`), C++ SDK header symbol
//! search (`search_api`), and example snippet search (`search_examples`),
//! mirroring `editor/rpc/tools/resources.cc`.

use std::collections::{BTreeMap, BTreeSet};
use std::env;
use std::fs;
use std::path::PathBuf;

use serde_json::{Value as JsonValue, json};

use crate::backend::{CallContext, CoreUiHost, SceneRuntimeHost, ToolOutput};
use crate::tools::assets::inspect_asset_local;
use crate::tools::guides::{
    DEFAULT_STRUCTURE_CAP, GUIDE_NAMES, build_guide, list_structure_files, project_structure_json,
};
use crate::util::{RES_PREFIX, is_res_path, percent_decode, suggest_one, truncate_utf8, walk_files};

const GUIDE_PREFIX: &str = "mercury://guides/";
const STRUCTURE_URI: &str = "mercury://project/structure";
const SCHEMA_URI: &str = "mercury://project/schema";
const ASSET_PREFIX: &str = "mercury://asset/";
const API_PREFIX: &str = "mercury://api/";
const EXAMPLE_PREFIX: &str = "mercury://examples/";

const KEYWORDS: &[&str] = &[
    "if",
    "for",
    "while",
    "switch",
    "catch",
    "return",
    "sizeof",
    "alignof",
    "decltype",
    "new",
    "delete",
    "throw",
    "noexcept",
    "static_assert",
    "requires",
    "concept",
    "template",
];

#[derive(Debug, Clone)]
struct ApiEntry {
    name: String,
    signature: String,
    doc: String,
    header: String,
}

fn is_identifier(text: &str) -> bool {
    let mut chars = text.chars();
    let Some(first) = chars.next() else {
        return false;
    };
    if !(first.is_ascii_alphabetic() || first == '_') {
        return false;
    }
    chars.all(|c| c.is_ascii_alphanumeric() || c == '_')
}

fn doc_before(lines: &[String], index: usize) -> String {
    if index == 0 {
        return String::new();
    }
    let mut i = index - 1;
    if lines[i].trim().is_empty() {
        if i == 0 {
            return String::new();
        }
        i -= 1;
    }
    let mut doc = Vec::new();
    let last = lines[i].trim();
    if last.contains("*/") {
        loop {
            let mut text = lines[i].trim().to_owned();
            let done = text.contains("/*");
            for marker in ["/**", "/*", "*/", "*"] {
                if let Some(rest) = text.strip_prefix(marker) {
                    text = rest.to_owned();
                }
            }
            let cleaned = text.trim();
            if !cleaned.is_empty() {
                doc.push(cleaned.to_owned());
            }
            if done || i == 0 {
                break;
            }
            i -= 1;
        }
    } else if last.starts_with("//") {
        loop {
            let trimmed = lines[i].trim();
            let Some(mut rest) = trimmed.strip_prefix("//") else {
                break;
            };
            if let Some(r) = rest.strip_prefix('/').or_else(|| rest.strip_prefix('!')) {
                rest = r;
            }
            let cleaned = rest.trim();
            if !cleaned.is_empty() {
                doc.push(cleaned.to_owned());
            }
            if i == 0 {
                break;
            }
            i -= 1;
        }
    } else {
        return String::new();
    }
    doc.reverse();
    let mut out = doc.join(" ");
    if out.len() > 600 {
        out = format!("{}...", truncate_utf8(&out, 597));
    }
    out
}

fn build_api_index(include_dirs: &[PathBuf]) -> Vec<ApiEntry> {
    let mut entries = Vec::new();
    for dir in include_dirs {
        if dir.file_name().and_then(|s| s.to_str()) == Some("include-glfw") {
            continue;
        }
        let dir_text = dir.to_string_lossy();
        if dir_text.contains("third_party") || !dir.is_dir() {
            continue;
        }
        for path in walk_files(dir, false, &|name| name == "third_party" || name == ".git") {
            let ext = path.extension().and_then(|s| s.to_str()).unwrap_or("");
            if !matches!(ext, "h" | "hpp" | "hxx") {
                continue;
            }
            let Ok(text) = fs::read_to_string(&path) else {
                continue;
            };
            let lines: Vec<String> = text
                .lines()
                .map(|l| l.strip_suffix('\r').unwrap_or(l).to_owned())
                .collect();

            let header = path
                .strip_prefix(dir)
                .map(|p| p.to_string_lossy().replace('\\', "/"))
                .unwrap_or_else(|_| path.to_string_lossy().replace('\\', "/"));

            let mut i = 0;
            while i < lines.len() {
                let trimmed = lines[i].trim();
                if trimmed.is_empty()
                    || trimmed.starts_with('#')
                    || trimmed.starts_with("//")
                    || trimmed.starts_with("/*")
                    || trimmed.starts_with('*')
                {
                    i += 1;
                    continue;
                }

                for prefix in ["class ", "struct ", "enum class ", "enum "] {
                    if let Some(rest) = trimmed.strip_prefix(prefix) {
                        let rest = rest.trim();
                        let name: String = rest
                            .chars()
                            .take_while(|c| c.is_ascii_alphanumeric() || *c == '_')
                            .collect();
                        if is_identifier(&name) {
                            entries.push(ApiEntry {
                                name,
                                signature: trimmed.to_owned(),
                                doc: doc_before(&lines, i),
                                header: header.clone(),
                            });
                        }
                        break;
                    }
                }

                if !trimmed.contains('(') {
                    i += 1;
                    continue;
                }
                let mut signature = trimmed.to_owned();
                let mut end = i;
                while !signature.contains(';')
                    && !signature.contains('{')
                    && end + 1 < lines.len()
                    && end - i < 3
                {
                    end += 1;
                    signature.push(' ');
                    signature.push_str(lines[end].trim());
                }
                if let Some(paren) = signature.find('(')
                    && paren > 0
                    && signature[paren..].contains(')')
                {
                    let before_paren = signature[..paren].trim_end();
                    let name_start = before_paren
                        .rfind(|c: char| !(c.is_ascii_alphanumeric() || c == '_'))
                        .map(|idx| idx + 1)
                        .unwrap_or(0);
                    let name = &before_paren[name_start..];
                    if is_identifier(name) && !KEYWORDS.contains(&name) {
                        let name_owned = name.to_owned();
                        let sig = if signature.len() > 400 {
                            format!("{}...", truncate_utf8(&signature, 397))
                        } else {
                            signature
                        };
                        entries.push(ApiEntry {
                            name: name_owned,
                            signature: sig,
                            doc: doc_before(&lines, i),
                            header: header.clone(),
                        });
                        i = end + 1;
                        continue;
                    }
                }
                i += 1;
            }
        }
    }
    entries
}

fn search_api_entries(entries: &[ApiEntry], query: &str, limit: usize) -> Vec<ApiEntry> {
    let wanted = query.to_ascii_lowercase();
    if wanted.is_empty() {
        return Vec::new();
    }
    let mut scored: Vec<(&ApiEntry, i32)> = Vec::new();
    for entry in entries {
        let name = entry.name.to_ascii_lowercase();
        let score = if name == wanted {
            100
        } else if name.starts_with(&wanted) {
            60
        } else if name.contains(&wanted) {
            30
        } else if entry.signature.to_ascii_lowercase().contains(&wanted) {
            10
        } else {
            continue;
        };
        scored.push((entry, score));
    }
    scored.sort_by(|a, b| b.1.cmp(&a.1).then_with(|| a.0.name.cmp(&b.0.name)));
    scored
        .into_iter()
        .take(limit)
        .map(|(e, _)| e.clone())
        .collect()
}

fn api_entry_json(entry: &ApiEntry) -> JsonValue {
    json!({
        "name": entry.name,
        "signature": entry.signature,
        "doc": entry.doc,
        "header": entry.header,
    })
}

pub fn handle_search_api(core: &dyn CoreUiHost, args: &JsonValue) -> ToolOutput {
    let Some(query) = args.get("query").and_then(JsonValue::as_str) else {
        return ToolOutput::err("query is required: a C++ symbol name or part of one");
    };
    let limit = match args.get("limit") {
        None | Some(JsonValue::Null) => 10usize,
        Some(v) => match v.as_i64() {
            Some(n) if n >= 1 => (n as usize).min(100),
            _ => return ToolOutput::err("limit must be an integer from 1 to 100"),
        },
    };
    let entries = build_api_index(&core.sdk_include_dirs());
    let indexed = entries.len();
    let results: Vec<JsonValue> = search_api_entries(&entries, query, limit)
        .iter()
        .map(api_entry_json)
        .collect();
    ToolOutput::ok(json!({
        "query": query,
        "results": results,
        "indexed": indexed,
    }))
}

// ------------------------------------------------------------ Examples index

#[derive(Debug, Clone)]
struct ExampleSnippet {
    id: String,
    example: String,
    file: String,
    kind: String,
    title: String,
    tags: Vec<String>,
    start_line: i64,
    end_line: i64,
    content: String,
}

fn tokenize_query(text: &str) -> Vec<String> {
    let mut out = Vec::new();
    let mut seen = BTreeSet::new();
    let mut push = |tok: &str| {
        let low = tok.to_ascii_lowercase();
        if low.len() >= 2 && seen.insert(low.clone()) {
            out.push(low);
        }
    };

    let bytes = text.as_bytes();
    let mut start: Option<usize> = None;
    for i in 0..=bytes.len() {
        let alnum = i < bytes.len() && bytes[i].is_ascii_alphanumeric();
        if !alnum {
            if let Some(s) = start.take() {
                let word = &text[s..i];
                let wb = word.as_bytes();
                let mut seg = 0;
                for j in 1..wb.len() {
                    let prev = wb[j - 1];
                    let cur = wb[j];
                    let next = if j + 1 < wb.len() { wb[j + 1] } else { 0 };
                    let boundary = (prev.is_ascii_lowercase() && cur.is_ascii_uppercase())
                        || (prev.is_ascii_uppercase()
                            && cur.is_ascii_uppercase()
                            && next.is_ascii_lowercase());
                    if boundary {
                        push(&word[seg..j]);
                        seg = j;
                    }
                }
                push(&word[seg..]);
            }
        } else if start.is_none() {
            start = Some(i);
        }
    }
    out
}

fn load_example_snippets(core: &dyn CoreUiHost) -> Vec<ExampleSnippet> {
    let mut candidates = Vec::new();
    if let Some(p) = core.examples_index_path() {
        candidates.push(p);
    }
    if let Ok(p) = env::var("MERCURY_EXAMPLES_INDEX")
        && !p.is_empty()
    {
        candidates.push(PathBuf::from(p));
    }
    if let Ok(exe) = env::current_exe()
        && let Some(dir) = exe.parent()
    {
        candidates.push(dir.join("../share/examples-index.json"));
        candidates.push(dir.join("../sdk/share/examples-index.json"));
        candidates.push(dir.join("share/examples-index.json"));
    }

    for cand in candidates {
        if !cand.is_file() {
            continue;
        }
        let Ok(raw) = fs::read_to_string(&cand) else {
            continue;
        };
        let Ok(doc) = serde_json::from_str::<JsonValue>(&raw) else {
            continue;
        };
        let Some(arr) = doc.get("snippets").and_then(JsonValue::as_array) else {
            continue;
        };
        let mut snippets = Vec::new();
        for item in arr {
            let Some(id) = item.get("id").and_then(JsonValue::as_str) else {
                continue;
            };
            if id.is_empty() {
                continue;
            }
            let tags = item
                .get("tags")
                .and_then(JsonValue::as_array)
                .map(|a| {
                    a.iter()
                        .filter_map(JsonValue::as_str)
                        .map(ToOwned::to_owned)
                        .collect()
                })
                .unwrap_or_default();
            snippets.push(ExampleSnippet {
                id: id.to_owned(),
                example: item
                    .get("example")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("")
                    .to_owned(),
                file: item
                    .get("file")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("")
                    .to_owned(),
                kind: item
                    .get("kind")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("")
                    .to_owned(),
                title: item
                    .get("title")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("")
                    .to_owned(),
                tags,
                start_line: item.get("start_line").and_then(JsonValue::as_i64).unwrap_or(1),
                end_line: item.get("end_line").and_then(JsonValue::as_i64).unwrap_or(1),
                content: item
                    .get("content")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("")
                    .to_owned(),
            });
        }
        return snippets;
    }
    Vec::new()
}

fn search_examples_index(
    snippets: &[ExampleSnippet],
    query: &str,
    limit: usize,
) -> Vec<(ExampleSnippet, i32)> {
    let q_tokens = tokenize_query(query);
    if q_tokens.is_empty() || snippets.is_empty() {
        return Vec::new();
    }
    let q_lower = query.trim().to_ascii_lowercase();

    let mut doc_freq: BTreeMap<&str, usize> = BTreeMap::new();
    for s in snippets {
        let mut blob = format!("{} {} {} ", s.title, s.file, s.example).to_ascii_lowercase();
        for tg in &s.tags {
            blob.push_str(&tg.to_ascii_lowercase());
            blob.push(' ');
        }
        blob.push_str(&s.content.to_ascii_lowercase());
        for tok in &q_tokens {
            if blob.contains(tok.as_str()) {
                *doc_freq.entry(tok.as_str()).or_insert(0) += 1;
            }
        }
    }
    let n_docs = (snippets.len() + 1) as f64;
    let idf: BTreeMap<&str, f64> = q_tokens
        .iter()
        .map(|tok| {
            let df = *doc_freq.get(tok.as_str()).unwrap_or(&0);
            (tok.as_str(), 1.0 + (n_docs / (df + 1) as f64).ln())
        })
        .collect();

    let mut hits: Vec<(&ExampleSnippet, i32)> = Vec::new();
    for s in snippets {
        let title_lower = s.title.to_ascii_lowercase();
        let id_lower = s.id.to_ascii_lowercase();
        let ex_lower = s.example.to_ascii_lowercase();
        let file_lower = s.file.to_ascii_lowercase();
        let body_lower = s.content.to_ascii_lowercase();

        let mut tag_set = BTreeSet::new();
        for tg in &s.tags {
            tag_set.insert(tg.to_ascii_lowercase());
            for sub in tokenize_query(tg) {
                tag_set.insert(sub);
            }
        }
        let title_tokens: BTreeSet<String> =
            tokenize_query(&format!("{} {} {}", s.title, s.example, s.file))
                .into_iter()
                .collect();

        let mut score = 0.0f64;
        if !q_lower.is_empty() {
            if title_lower == q_lower || id_lower == q_lower {
                score += 120.0;
            } else if title_lower.contains(&q_lower) {
                score += 50.0;
            }
            if body_lower.contains(&q_lower) {
                score += 20.0;
            }
        }

        let mut matched = 0usize;
        for tok in &q_tokens {
            let mut tok_score = 0.0;
            if title_tokens.contains(tok) {
                tok_score += 30.0;
            } else if title_lower.contains(tok.as_str()) || id_lower.contains(tok.as_str()) {
                tok_score += 18.0;
            }
            if tag_set.contains(tok) {
                tok_score += 25.0;
            }
            if ex_lower.contains(tok.as_str()) || file_lower.contains(tok.as_str()) {
                tok_score += 12.0;
            }
            let count = body_lower.match_indices(tok.as_str()).take(5).count();
            if count > 0 {
                tok_score += 10.0 + (count as f64) * 3.0;
            }
            if tok_score > 0.0 {
                matched += 1;
                score += tok_score * idf[tok.as_str()];
            }
        }
        if matched == 0 {
            continue;
        }
        if matched > 1 {
            score += (matched * 30) as f64;
        }
        if s.kind.starts_with("cpp_") {
            score += 5.0;
        }
        hits.push((s, score.round() as i32));
    }

    hits.sort_by(|a, b| b.1.cmp(&a.1).then_with(|| a.0.id.cmp(&b.0.id)));
    hits.into_iter()
        .take(limit)
        .map(|(s, sc)| (s.clone(), sc))
        .collect()
}

pub fn handle_search_examples(core: &dyn CoreUiHost, args: &JsonValue) -> ToolOutput {
    let Some(raw_query) = args.get("query").and_then(JsonValue::as_str) else {
        return ToolOutput::err("query is required: keywords, class, or API to search for");
    };
    let query = raw_query.trim();
    if query.is_empty() {
        return ToolOutput::err("query must not be empty");
    }
    let limit = match args.get("limit") {
        None | Some(JsonValue::Null) => 10usize,
        Some(v) => match v.as_i64() {
            Some(n) if n >= 1 => (n as usize).min(30),
            _ => return ToolOutput::err("limit must be a positive integer"),
        },
    };
    let include_content = args
        .get("include_content")
        .and_then(JsonValue::as_bool)
        .unwrap_or(false);

    let snippets = load_example_snippets(core);
    let indexed = snippets.len();
    let results: Vec<JsonValue> = search_examples_index(&snippets, query, limit)
        .into_iter()
        .map(|(s, score)| {
            let mut entry = json!({
                "id": s.id,
                "uri": format!("{EXAMPLE_PREFIX}{}", s.id),
                "example": s.example,
                "file": s.file,
                "kind": s.kind,
                "title": s.title,
                "tags": s.tags,
                "start_line": s.start_line,
                "end_line": s.end_line,
                "score": score,
            });
            if include_content {
                entry["content"] = JsonValue::String(s.content);
            }
            entry
        })
        .collect();

    ToolOutput::ok(json!({
        "query": query,
        "results": results,
        "indexed": indexed,
    }))
}

// ----------------------------------------------------- __resources/list|read

fn content_response(uri: &str, mime_type: &str, text: String) -> ToolOutput {
    ToolOutput::ok(json!({
        "contents": [{
            "uri": uri,
            "mimeType": mime_type,
            "text": text,
        }]
    }))
}

pub fn handle_list_resources() -> ToolOutput {
    let mut resources = Vec::new();
    for &name in GUIDE_NAMES {
        resources.push(json!({
            "uri": format!("{GUIDE_PREFIX}{name}"),
            "name": name,
            "mimeType": "text/markdown",
            "description": format!(
                "The Mercury guide for AI agents ({name}), generated from the open project: engine conventions, workflow, tool catalogue and project facts."
            ),
        }));
    }
    resources.push(json!({
        "uri": STRUCTURE_URI,
        "name": "project-structure",
        "mimeType": "application/json",
        "description": "The open project's files grouped by kind (project file, maps, prefabs, scripts, ui, input, animators, data_assets, models, textures, audio) as res:// paths, at most 2000 in all; `truncated` says when some were left out and `counts` has the true sizes.",
    }));
    resources.push(json!({
        "uri": SCHEMA_URI,
        "name": "project-schema",
        "mimeType": "application/json",
        "description": "Every component, script and asset type the engine knows, with their fields, types, defaults, methods and enum values.",
    }));

    let templates = json!([
        {"uriTemplate": format!("{ASSET_PREFIX}{{+path}}"), "name": "asset", "mimeType": "application/json"},
        {"uriTemplate": format!("{API_PREFIX}{{symbol}}"), "name": "api", "mimeType": "application/json"},
        {"uriTemplate": format!("{EXAMPLE_PREFIX}{{id}}"), "name": "example-snippet", "mimeType": "text/plain"},
    ]);

    ToolOutput::ok(json!({
        "resources": resources,
        "templates": templates,
    }))
}

pub async fn handle_read_resource(
    ctx: &CallContext,
    core: &dyn CoreUiHost,
    scene: Option<&dyn SceneRuntimeHost>,
    args: &JsonValue,
) -> ToolOutput {
    let Some(uri) = args.get("uri").and_then(JsonValue::as_str) else {
        return ToolOutput::err("uri is required: the resource URI to read");
    };

    if let Some(guide_name) = uri.strip_prefix(GUIDE_PREFIX)
        && let Some(guide) = build_guide(ctx, core, guide_name)
    {
        return content_response(uri, "text/markdown", guide);
    }

    if uri == STRUCTURE_URI {
        let Some(proj) = core.project() else {
            return ToolOutput::err("no project is open in the editor");
        };
        let payload = project_structure_json(&proj, Some(DEFAULT_STRUCTURE_CAP));
        return content_response(
            uri,
            "application/json",
            serde_json::to_string(&payload).unwrap_or_default(),
        );
    }

    if uri == SCHEMA_URI {
        let schema_json = core
            .schema_registry()
            .to_json()
            .unwrap_or_else(|_| r#"{"components":[],"asset_types":[]}"#.to_owned());
        return content_response(uri, "application/json", schema_json);
    }

    if let Some(encoded) = uri.strip_prefix(ASSET_PREFIX) {
        let Some(proj) = core.project() else {
            return ToolOutput::err("no project is open in the editor");
        };
        let Some(decoded) = percent_decode(encoded).filter(|s| !s.is_empty()) else {
            return ToolOutput::err(format!(
                "bad asset URI {uri}: expected mercury://asset/<path inside the project>"
            ));
        };
        let res_path = if is_res_path(&decoded) {
            decoded
        } else {
            format!("{RES_PREFIX}{decoded}")
        };
        if let Some(sc) = scene {
            let out = sc
                .invoke_scene("inspect_asset", &json!({"res_path": res_path}))
                .await;
            if out.ok {
                return content_response(uri, "application/json", out.result_json());
            }
        }
        match inspect_asset_local(&proj.root, &res_path) {
            Ok(val) => {
                return content_response(
                    uri,
                    "application/json",
                    serde_json::to_string(&val).unwrap_or_default(),
                );
            }
            Err(err) => {
                let candidates: Vec<String> = list_structure_files(&proj.root)
                    .into_iter()
                    .filter_map(|p| p.strip_prefix(RES_PREFIX).map(ToOwned::to_owned))
                    .collect();
                let wanted = res_path.strip_prefix(RES_PREFIX).unwrap_or(&res_path);
                let cand_refs: Vec<&str> = candidates.iter().map(String::as_str).collect();
                let suggestion = suggest_one(wanted, &cand_refs)
                    .filter(|s| s != wanted)
                    .map(|s| format!("{ASSET_PREFIX}{s}"))
                    .unwrap_or_default();
                return ToolOutput::err_with_suggestion(err, suggestion);
            }
        }
    }

    if let Some(encoded) = uri.strip_prefix(API_PREFIX) {
        let Some(decoded) = percent_decode(encoded).filter(|s| !s.is_empty()) else {
            return ToolOutput::err(format!("bad API URI {uri}: expected mercury://api/<symbol>"));
        };
        let entries = build_api_index(&core.sdk_include_dirs());
        let results = search_api_entries(&entries, &decoded, 1);
        let Some(first) = results.first() else {
            return ToolOutput::err_with_suggestion(
                format!("no API symbol matches {decoded}"),
                "use the search_api tool with part of a name",
            );
        };
        return content_response(
            uri,
            "application/json",
            serde_json::to_string(&api_entry_json(first)).unwrap_or_default(),
        );
    }

    if let Some(encoded) = uri.strip_prefix(EXAMPLE_PREFIX) {
        let Some(decoded) = percent_decode(encoded).filter(|s| !s.is_empty()) else {
            return ToolOutput::err(format!(
                "bad example URI {uri}: expected mercury://examples/<id>"
            ));
        };
        let snippets = load_example_snippets(core);
        let want = decoded.trim();
        let found = snippets
            .iter()
            .find(|s| s.id == want)
            .or_else(|| snippets.iter().find(|s| s.id.eq_ignore_ascii_case(want)));
        let Some(snippet) = found else {
            let ids: Vec<&str> = snippets.iter().map(|s| s.id.as_str()).collect();
            let sug = suggest_one(want, &ids)
                .map(|s| format!("{EXAMPLE_PREFIX}{s}"))
                .unwrap_or_else(|| "use search_examples to discover snippet ids".to_owned());
            return ToolOutput::err_with_suggestion(format!("unknown example snippet {want}"), sug);
        };
        return content_response(uri, "text/plain", snippet.content.clone());
    }

    let mut fixed_uris: Vec<String> = GUIDE_NAMES
        .iter()
        .map(|n| format!("{GUIDE_PREFIX}{n}"))
        .collect();
    fixed_uris.push(STRUCTURE_URI.to_owned());
    fixed_uris.push(SCHEMA_URI.to_owned());
    let refs: Vec<&str> = fixed_uris.iter().map(String::as_str).collect();
    let suggestion = suggest_one(uri, &refs).unwrap_or_default();
    ToolOutput::err_with_suggestion(format!("unknown resource {uri}"), suggestion)
}
