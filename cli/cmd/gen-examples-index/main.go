// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Command gen-examples-index builds sdk/share/examples-index.json from the
// engine's examples/ directory at build time.
package main

import (
	"flag"
	"fmt"
	"os"

	"git.smadhur.dev/mercury/cli/internal/examplesindex"
)

func main() {
	examplesDir := flag.String("examples", "", "Path to the Mercury examples/ directory")
	outPath := flag.String("out", "", "Output path for examples-index.json")
	flag.Parse()

	if *examplesDir == "" || *outPath == "" {
		fmt.Fprintln(os.Stderr, "usage: gen-examples-index --examples <dir> --out <examples-index.json>")
		os.Exit(2)
	}

	idx, err := examplesindex.Generate(*examplesDir)
	if err != nil {
		fmt.Fprintf(os.Stderr, "gen-examples-index: %v\n", err)
		os.Exit(1)
	}
	if err := idx.Save(*outPath); err != nil {
		fmt.Fprintf(os.Stderr, "gen-examples-index: %v\n", err)
		os.Exit(1)
	}
}
