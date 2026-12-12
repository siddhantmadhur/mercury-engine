// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package projectnew scaffolds new layout-v2 Mercury Engine projects from the CLI.
package projectnew

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"git.smadhur.dev/mercury/cli/internal/projectbuild"
	"git.smadhur.dev/mercury/cli/internal/version"
)

// Options controls `mercury new` project creation.
type Options struct {
	Name   string
	Dir    string // parent directory; defaults to current working directory
	Is3D   bool
	Engine string // optional engine_version override; defaults to version.Version
}

// Result describes the scaffolded project.
type Result struct {
	Name       string `json:"name"`
	Target     string `json:"target"`
	Root       string `json:"root"`
	Project    string `json:"project"`
	MainMap    string `json:"main_map"`
	Mode       string `json:"mode"`
	Layout     int    `json:"layout_version"`
	CmakeLists string `json:"cmake_lists"`
}

func validateFolderName(name string) error {
	if name == "" || name == "." || name == ".." ||
		strings.ContainsRune(name, '/') ||
		strings.ContainsRune(name, '\\') ||
		strings.ContainsRune(name, '\x00') {
		return errors.New("the project needs a valid folder name")
	}
	return nil
}

func isDirEmpty(dir string) (bool, error) {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return false, err
	}
	return len(entries) == 0, nil
}

func renderMproj(name, target, engineVer string) string {
	return fmt.Sprintf(`[project]
format = 2
editor_version = %s

[project.props]
engine_version = %s
layout_version = %d
main_map = "res://Content/Maps/main.mmap"
name = %s

[[build]]
[build.props]
target = %s

[[window]]
[window.props]
height = 720
title = %s
width = 1280
`,
		strconv.Quote(engineVer),
		strconv.Quote(engineVer),
		projectbuild.LatestLayoutVersion,
		strconv.Quote(name),
		strconv.Quote(target),
		strconv.Quote(name),
	)
}

func renderMainMap(rootName string, is3D bool) string {
	quotedRoot := strconv.Quote(rootName)
	if !is3D {
		return fmt.Sprintf(`[mmap]
format = 2

[[node]]
name = %s

[[component]]
node = "."
type = "Transform"

[[node]]
name = "Camera"
parent = "."

[[component]]
node = "Camera"
type = "Transform"

[[component]]
node = "Camera"
type = "Camera"
[component.props]
fit_height = 90.0
`, quotedRoot)
	}

	return fmt.Sprintf(`[mmap]
format = 2

[[node]]
name = %s

[[component]]
node = "."
type = "Transform"

[[node]]
name = "Camera"
parent = "."

[[component]]
node = "Camera"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 3.0, 8.0] }
rotation = { vec3 = [-15.0, 0.0, 0.0] }

[[component]]
node = "Camera"
type = "Camera"

[[node]]
name = "Sun"
parent = "."

[[component]]
node = "Sun"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 6.0, 0.0] }
rotation = { vec3 = [-50.0, -30.0, 0.0] }

[[component]]
node = "Sun"
type = "DirectionalLight"

[[node]]
name = "Ground"
parent = "."

[[component]]
node = "Ground"
type = "Transform"
[component.props]
scale = { vec3 = [20.0, 1.0, 20.0] }

[[component]]
node = "Ground"
type = "MeshRenderer"
[component.props]
color = { color = [0.55, 0.58, 0.62, 1.0] }
mesh = "plane"

[[component]]
node = "Ground"
type = "BoxCollider"
[component.props]
size = { vec3 = [1.0, 0.01, 1.0] }

[[node]]
name = "Cube"
parent = "."

[[component]]
node = "Cube"
type = "Transform"
[component.props]
position = { vec3 = [0.0, 0.5, 0.0] }

[[component]]
node = "Cube"
type = "MeshRenderer"

[[component]]
node = "Cube"
type = "BoxCollider"
`, quotedRoot)
}

const defaultMaterialAsset = `[masset]
format = 2
type = "Material"
[masset.props]
color = { color = [1.0, 1.0, 1.0, 1.0] }
roughness = 0.5
metallic = 0.0
`

const gitignoreText = `# Build output and editor caches
.mercury/
.clangd
compile_commands.json
`

// Create scaffolds a new layout-v2 Mercury project matching the Editor's
// Templates::CreateProject layout.
func Create(opts Options) (Result, error) {
	if err := validateFolderName(opts.Name); err != nil {
		return Result{}, err
	}
	parent := strings.TrimSpace(opts.Dir)
	if parent == "" {
		parent = "."
	}
	absParent, err := filepath.Abs(parent)
	if err != nil {
		return Result{}, err
	}
	if resolved, err := filepath.EvalSymlinks(absParent); err == nil {
		absParent = resolved
	}
	root := filepath.Join(absParent, opts.Name)

	if info, err := os.Lstat(root); err == nil {
		if !info.IsDir() {
			return Result{}, fmt.Errorf("%s already exists and is not a directory", root)
		}
		empty, err := isDirEmpty(root)
		if err != nil {
			return Result{}, err
		}
		if !empty {
			return Result{}, fmt.Errorf("%s already exists and is not empty", root)
		}
	} else if !errors.Is(err, os.ErrNotExist) {
		return Result{}, err
	}

	target := projectbuild.ToTargetName(opts.Name)
	if !projectbuild.IsValidTargetName(target) {
		return Result{}, fmt.Errorf("invalid derived target name %q", target)
	}

	engineVer := strings.TrimSpace(opts.Engine)
	if engineVer == "" {
		engineVer = version.Version
		if engineVer == "" {
			engineVer = "dev"
		}
	}

	dirs := []string{
		filepath.Join(root, "Source"),
		filepath.Join(root, "Extensions"),
		filepath.Join(root, "Content", "Maps"),
		filepath.Join(root, "Content", "Materials"),
		filepath.Join(root, ".mercury", "cmake"),
	}
	for _, d := range dirs {
		if err := os.MkdirAll(d, 0o755); err != nil {
			return Result{}, fmt.Errorf("could not create %s: %w", d, err)
		}
	}

	mprojPath := filepath.Join(root, target+".mproj")
	mainMapPath := filepath.Join(root, "Content", "Maps", "main.mmap")
	defaultMatPath := filepath.Join(root, "Content", "Materials", "default.masset")
	gitignorePath := filepath.Join(root, ".gitignore")
	cmakePath := filepath.Join(root, ".mercury", "cmake", "CMakeLists.txt")

	cmakeText, err := projectbuild.RenderCMakeLists(projectbuild.ProjectConfig{
		Root:          root,
		File:          mprojPath,
		Name:          opts.Name,
		LayoutVersion: projectbuild.LatestLayoutVersion,
		Target:        target,
	})
	if err != nil {
		return Result{}, err
	}

	files := map[string]string{
		mprojPath:      renderMproj(opts.Name, target, engineVer),
		gitignorePath:  gitignoreText,
		mainMapPath:    renderMainMap(opts.Name, opts.Is3D),
		defaultMatPath: defaultMaterialAsset,
		cmakePath:      cmakeText,
	}
	for path, content := range files {
		if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
			return Result{}, fmt.Errorf("could not write %s: %w", path, err)
		}
	}

	mode := "2d"
	if opts.Is3D {
		mode = "3d"
	}
	return Result{
		Name:       opts.Name,
		Target:     target,
		Root:       root,
		Project:    mprojPath,
		MainMap:    mainMapPath,
		Mode:       mode,
		Layout:     projectbuild.LatestLayoutVersion,
		CmakeLists: cmakePath,
	}, nil
}
