// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Case-insensitive Damerau-Levenshtein did-you-mean suggestions.
//!
//! Mirrors `Mercury::introspection::Suggest` (`mercury/introspection/introspection.cc`).

/// Restricted Damerau-Levenshtein (optimal string alignment) distance,
/// case-insensitive, operating on Unicode scalar values.
pub fn edit_distance(a: &str, b: &str) -> usize {
    let x: Vec<char> = a.chars().flat_map(char::to_lowercase).collect();
    let y: Vec<char> = b.chars().flat_map(char::to_lowercase).collect();
    let n = x.len();
    let m = y.len();
    if n == 0 {
        return m;
    }
    if m == 0 {
        return n;
    }

    let mut prev2 = vec![0usize; m + 1];
    let mut prev: Vec<usize> = (0..=m).collect();
    let mut cur = vec![0usize; m + 1];

    for i in 1..=n {
        cur[0] = i;
        for j in 1..=m {
            let sub_cost = usize::from(x[i - 1] != y[j - 1]);
            let mut best = (prev[j - 1] + sub_cost)
                .min(prev[j] + 1)
                .min(cur[j - 1] + 1);
            if i > 1 && j > 1 && x[i - 1] == y[j - 2] && x[i - 2] == y[j - 1] {
                best = best.min(prev2[j - 2] + 1);
            }
            cur[j] = best;
        }
        prev2.copy_from_slice(&prev);
        prev.copy_from_slice(&cur);
    }

    prev[m]
}

/// Maximum edit distance allowed for a mistyped word of length `word_len`.
pub fn suggest_limit(word_len: usize) -> usize {
    if word_len <= 3 {
        1
    } else {
        (word_len / 3).max(2)
    }
}

/// Returns up to `max` closest candidates to `word` ordered by `(distance, name)`.
///
/// Candidates beyond [`suggest_limit`] are excluded so unrelated words never produce a suggestion.
pub fn suggest<S: AsRef<str>>(word: &str, candidates: &[S], max: usize) -> Vec<String> {
    if max == 0 || word.is_empty() {
        return Vec::new();
    }
    let limit = suggest_limit(word.chars().count());
    let mut matches: Vec<(usize, &str)> = Vec::new();
    for candidate in candidates {
        let candidate = candidate.as_ref();
        if candidate.is_empty() {
            continue;
        }
        let dist = edit_distance(word, candidate);
        if dist <= limit {
            matches.push((dist, candidate));
        }
    }
    matches.sort_by(|a, b| a.0.cmp(&b.0).then_with(|| a.1.cmp(b.1)));
    matches
        .into_iter()
        .take(max)
        .map(|(_, name)| name.to_owned())
        .collect()
}

/// Suggests the closest existing `res://` path by comparing file names.
pub fn suggest_res_path(res_path: &str, all_files: &[String]) -> Option<String> {
    let name = res_path
        .rsplit('/')
        .next()
        .unwrap_or("")
        .to_ascii_lowercase();
    if name.is_empty() {
        return None;
    }
    let limit = suggest_limit(name.chars().count());
    let mut best: Option<&str> = None;
    let mut best_distance = limit + 1;

    for candidate in all_files {
        let candidate_name = candidate
            .rsplit('/')
            .next()
            .unwrap_or("")
            .to_ascii_lowercase();
        if candidate_name == name {
            continue;
        }
        let dist = edit_distance(&name, &candidate_name);
        if dist < best_distance {
            best_distance = dist;
            best = Some(candidate.as_str());
        }
    }
    best.map(ToOwned::to_owned)
}
