// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use serde::{Deserialize, Serialize};

use crate::Value;

/// A single key/value property entry.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct Property {
    pub key: String,
    pub value: Value,
}

/// Ordered key/value list used for both section attributes and `[tag.props]` properties.
///
/// Mirrors `Mercury::mtext::PropertyList`.
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct PropertyList {
    items: Vec<Property>,
}

impl PropertyList {
    pub fn new() -> Self {
        Self { items: Vec::new() }
    }

    pub fn get(&self, key: &str) -> Option<&Value> {
        self.items.iter().find(|p| p.key == key).map(|p| &p.value)
    }

    pub fn get_mut(&mut self, key: &str) -> Option<&mut Value> {
        self.items
            .iter_mut()
            .find(|p| p.key == key)
            .map(|p| &mut p.value)
    }

    /// Replaces the existing value for `key` or appends a new entry.
    pub fn set(&mut self, key: impl Into<String>, value: impl Into<Value>) {
        let key = key.into();
        let value = value.into();
        if let Some(existing) = self.get_mut(&key) {
            *existing = value;
            return;
        }
        self.items.push(Property { key, value });
    }

    /// Removes the entry for `key`, returning `true` if it existed.
    pub fn remove(&mut self, key: &str) -> bool {
        if let Some(idx) = self.items.iter().position(|p| p.key == key) {
            self.items.remove(idx);
            true
        } else {
            false
        }
    }

    pub fn has(&self, key: &str) -> bool {
        self.get(key).is_some()
    }

    pub fn get_str<'a>(&'a self, key: &str, fallback: &'a str) -> &'a str {
        self.get(key).and_then(Value::as_str).unwrap_or(fallback)
    }

    pub fn get_string(&self, key: &str, fallback: &str) -> String {
        self.get_str(key, fallback).to_owned()
    }

    pub fn get_int(&self, key: &str, fallback: i64) -> i64 {
        self.get(key).and_then(Value::to_int).unwrap_or(fallback)
    }

    pub fn get_float(&self, key: &str, fallback: f64) -> f64 {
        self.get(key).and_then(Value::to_float).unwrap_or(fallback)
    }

    pub fn get_bool(&self, key: &str, fallback: bool) -> bool {
        self.get(key).and_then(Value::to_bool).unwrap_or(fallback)
    }

    pub fn items(&self) -> &[Property] {
        &self.items
    }

    pub fn iter(&self) -> std::slice::Iter<'_, Property> {
        self.items.iter()
    }

    pub fn iter_mut(&mut self) -> std::slice::IterMut<'_, Property> {
        self.items.iter_mut()
    }

    pub fn len(&self) -> usize {
        self.items.len()
    }

    pub fn is_empty(&self) -> bool {
        self.items.is_empty()
    }

    pub fn clear(&mut self) {
        self.items.clear();
    }
}

impl<'a> IntoIterator for &'a PropertyList {
    type Item = &'a Property;
    type IntoIter = std::slice::Iter<'a, Property>;

    fn into_iter(self) -> Self::IntoIter {
        self.items.iter()
    }
}

impl<'a> IntoIterator for &'a mut PropertyList {
    type Item = &'a mut Property;
    type IntoIter = std::slice::IterMut<'a, Property>;

    fn into_iter(self) -> Self::IntoIter {
        self.items.iter_mut()
    }
}

impl IntoIterator for PropertyList {
    type Item = Property;
    type IntoIter = std::vec::IntoIter<Property>;

    fn into_iter(self) -> Self::IntoIter {
        self.items.into_iter()
    }
}

/// One `[tag]` header or `[[tag]]` section in an `mtext` document.
///
/// Equality intentionally ignores `line` (matching `Mercury::mtext::Section::operator==`).
#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct Section {
    pub tag: String,
    pub attributes: PropertyList,
    pub properties: PropertyList,
    /// 1-based source line of the section header (`0` if constructed programmatically).
    pub line: usize,
}

impl Section {
    pub fn new(tag: impl Into<String>) -> Self {
        Self {
            tag: tag.into(),
            attributes: PropertyList::new(),
            properties: PropertyList::new(),
            line: 0,
        }
    }
}

impl PartialEq for Section {
    fn eq(&self, other: &Self) -> bool {
        self.tag == other.tag
            && self.attributes == other.attributes
            && self.properties == other.properties
    }
}

/// A parsed or programmatically constructed `mtext` (TOML format 2) document.
///
/// The first section (`sections[0]`) is the file header `[tag]`, and any
/// subsequent sections are `[[tag]]` array-of-tables entries.
#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct Document {
    pub sections: Vec<Section>,
}

impl Document {
    pub fn new() -> Self {
        Self {
            sections: Vec::new(),
        }
    }

    pub fn add(&mut self, tag: impl Into<String>) -> &mut Section {
        self.sections.push(Section::new(tag));
        self.sections
            .last_mut()
            .expect("section just pushed must exist")
    }

    pub fn header(&self) -> Option<&Section> {
        self.sections.first()
    }

    pub fn header_mut(&mut self) -> Option<&mut Section> {
        self.sections.first_mut()
    }

    pub fn find(&self, tag: &str) -> Option<&Section> {
        self.sections.iter().find(|s| s.tag == tag)
    }

    pub fn find_mut(&mut self, tag: &str) -> Option<&mut Section> {
        self.sections.iter_mut().find(|s| s.tag == tag)
    }

    pub fn find_all<'a>(&'a self, tag: &'a str) -> Vec<&'a Section> {
        self.sections.iter().filter(|s| s.tag == tag).collect()
    }
}

/// Declared keys of a section, split between the `[[tag]]` header attributes and `[tag.props]`.
///
/// Mirrors `Mercury::mtext::KeySpec`.
#[derive(Debug, Clone, Copy)]
pub struct KeySpec<'a> {
    pub tag: &'a str,
    pub attributes: &'a [&'a str],
    pub properties: &'a [&'a str],
    /// When `true`, `[tag.props]` is validated against the schema/type registry instead.
    pub open_properties: bool,
}

impl<'a> KeySpec<'a> {
    pub fn all_known_keys(&self) -> Vec<String> {
        let mut keys = Vec::with_capacity(self.attributes.len() + self.properties.len());
        keys.extend(self.attributes.iter().map(|k| (*k).to_owned()));
        keys.extend(self.properties.iter().map(|k| (*k).to_owned()));
        keys
    }
}

/// Kind of key mismatch found by [`check_keys`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum KeyIssueKind {
    /// Not a declared key of the `[[tag]]` section header.
    UnknownAttribute,
    /// Not a declared key of `[tag.props]`.
    UnknownProperty,
    /// Declared on `[[tag]]`, but written inside `[tag.props]`.
    MisplacedProperty,
    /// Declared in `[tag.props]`, but written on `[[tag]]`.
    MisplacedAttribute,
}

/// One unknown or misplaced key reported by [`check_keys`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct KeyIssue {
    pub kind: KeyIssueKind,
    pub line: usize,
    pub key: String,
    pub tag: String,
}

impl KeyIssue {
    /// Formats the issue message identically to C++ `Mercury::mtext::KeyIssue::Message`.
    pub fn message(&self) -> String {
        match self.kind {
            KeyIssueKind::UnknownAttribute => {
                format!(
                    "unknown key \"{}\" on [[{}]] at line {}",
                    self.key, self.tag, self.line
                )
            }
            KeyIssueKind::UnknownProperty => {
                format!(
                    "unknown key \"{}\" in [{}.props] at line {}",
                    self.key, self.tag, self.line
                )
            }
            KeyIssueKind::MisplacedProperty => {
                format!(
                    "key \"{}\" belongs on the [[{}]] section line, not in [{}.props] (line {})",
                    self.key, self.tag, self.tag, self.line
                )
            }
            KeyIssueKind::MisplacedAttribute => {
                format!(
                    "key \"{}\" belongs in [{}.props], not on the [[{}]] section line (line {})",
                    self.key, self.tag, self.tag, self.line
                )
            }
        }
    }
}

/// Reports every key of `section` not declared by `spec` and every declared key placed in the
/// wrong table (`[[tag]]` vs `[tag.props]`).
pub fn check_keys(section: &Section, spec: &KeySpec<'_>) -> Vec<KeyIssue> {
    let mut issues = Vec::new();
    for attr in &section.attributes {
        if spec.attributes.contains(&attr.key.as_str()) {
            continue;
        }
        let kind = if spec.properties.contains(&attr.key.as_str()) {
            KeyIssueKind::MisplacedAttribute
        } else {
            KeyIssueKind::UnknownAttribute
        };
        issues.push(KeyIssue {
            kind,
            line: section.line,
            key: attr.key.clone(),
            tag: section.tag.clone(),
        });
    }
    if spec.open_properties {
        return issues;
    }
    for prop in &section.properties {
        if spec.properties.contains(&prop.key.as_str()) {
            continue;
        }
        let kind = if spec.attributes.contains(&prop.key.as_str()) {
            KeyIssueKind::MisplacedProperty
        } else {
            KeyIssueKind::UnknownProperty
        };
        issues.push(KeyIssue {
            kind,
            line: section.line,
            key: prop.key.clone(),
            tag: section.tag.clone(),
        });
    }
    issues
}

/// Copies any misplaced keys into the table the loader reads without removing the original.
pub fn accept_misplaced_keys(section: &mut Section, spec: &KeySpec<'_>) {
    for &key in spec.attributes {
        if section.attributes.has(key) {
            continue;
        }
        if let Some(value) = section.properties.get(key).cloned() {
            section.attributes.set(key, value);
        }
    }
    if spec.open_properties {
        return;
    }
    for &key in spec.properties {
        if section.properties.has(key) {
            continue;
        }
        if let Some(value) = section.attributes.get(key).cloned() {
            section.properties.set(key, value);
        }
    }
}

/// Finds `key` in `section.attributes` first, then `section.properties`.
pub fn find_key<'a>(section: &'a Section, key: &str) -> Option<&'a Value> {
    section
        .attributes
        .get(key)
        .or_else(|| section.properties.get(key))
}

pub fn get_string_key(section: &Section, key: &str, fallback: &str) -> String {
    find_key(section, key)
        .and_then(Value::as_str)
        .unwrap_or(fallback)
        .to_owned()
}

pub fn get_float_key(section: &Section, key: &str, fallback: f64) -> f64 {
    find_key(section, key)
        .and_then(Value::to_float)
        .unwrap_or(fallback)
}

pub fn get_int_key(section: &Section, key: &str, fallback: i64) -> i64 {
    find_key(section, key)
        .and_then(Value::to_int)
        .unwrap_or(fallback)
}

pub fn get_bool_key(section: &Section, key: &str, fallback: bool) -> bool {
    find_key(section, key)
        .and_then(Value::to_bool)
        .unwrap_or(fallback)
}
