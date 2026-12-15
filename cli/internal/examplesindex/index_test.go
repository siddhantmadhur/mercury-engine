// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package examplesindex

import (
	"path/filepath"
	"testing"
)

func TestGenerateAndSearchRanking(t *testing.T) {
	examplesDir := filepath.Join("..", "..", "..", "examples")
	idx, err := Generate(examplesDir)
	if err != nil {
		t.Fatalf("Generate(%s): %v", examplesDir, err)
	}
	if len(idx.Snippets) < 20 {
		t.Fatalf("expected >= 20 snippets from examples/, got %d", len(idx.Snippets))
	}

	// Determinism: generating twice produces identical IDs in identical order.
	idx2, err := Generate(examplesDir)
	if err != nil {
		t.Fatal(err)
	}
	if len(idx.Snippets) != len(idx2.Snippets) {
		t.Fatalf("non-deterministic snippet count: %d vs %d", len(idx.Snippets), len(idx2.Snippets))
	}
	for i := range idx.Snippets {
		if idx.Snippets[i].ID != idx2.Snippets[i].ID {
			t.Fatalf("non-deterministic snippet[%d]: %s vs %s", i, idx.Snippets[i].ID, idx2.Snippets[i].ID)
		}
	}

	// Save & Load round-trip.
	outPath := filepath.Join(t.TempDir(), "examples-index.json")
	if err := idx.Save(outPath); err != nil {
		t.Fatal(err)
	}
	loaded, err := Load(outPath)
	if err != nil {
		t.Fatal(err)
	}
	if len(loaded.Snippets) != len(idx.Snippets) {
		t.Fatalf("loaded %d snippets, want %d", len(loaded.Snippets), len(idx.Snippets))
	}

	// Search ranking test: "CharacterController jump" must rank roll_a_ball or monkey_ball at the top.
	hits := loaded.Search("CharacterController jump", 5)
	if len(hits) == 0 {
		t.Fatal("expected hits for 'CharacterController jump'")
	}
	topEx := hits[0].Snippet.Example
	if topEx != "roll_a_ball" && topEx != "monkey_ball" {
		t.Fatalf("top hit for 'CharacterController jump' = %s (%s), want roll_a_ball or monkey_ball",
			hits[0].Snippet.ID, topEx)
	}
	sawRollOrMonkey := map[string]bool{}
	for _, h := range hits {
		sawRollOrMonkey[h.Snippet.Example] = true
	}
	if !sawRollOrMonkey["roll_a_ball"] || !sawRollOrMonkey["monkey_ball"] {
		t.Fatalf("expected both roll_a_ball and monkey_ball in top hits for 'CharacterController jump', got %+v", hits)
	}

	// Exact ID lookup.
	sn, ok := loaded.FindByID(hits[0].Snippet.ID)
	if !ok || sn.Content == "" {
		t.Fatalf("FindByID(%q) failed", hits[0].Snippet.ID)
	}
}
