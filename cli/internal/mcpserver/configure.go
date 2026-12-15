// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package mcpserver

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"strings"
)

// ConfigureClient identifies a supported MCP client for `mercury mcp configure`.
type ConfigureClient string

const (
	ClientClaudeCode    ConfigureClient = "claude-code"
	ClientCodex         ConfigureClient = "codex"
	ClientCursor        ConfigureClient = "cursor"
	ClientClaudeDesktop ConfigureClient = "claude-desktop"
	ClientVSCode        ConfigureClient = "vscode"
)

// SupportedConfigureClients lists every target `mercury mcp configure` supports.
var SupportedConfigureClients = []ConfigureClient{
	ClientClaudeCode,
	ClientCodex,
	ClientCursor,
	ClientClaudeDesktop,
	ClientVSCode,
}

// ConfigureOptions controls how `mercury mcp configure` writes a client config.
type ConfigureOptions struct {
	Client       ConfigureClient
	Command      string   // Executable name or path; defaults to "mercury".
	ExtraArgs    []string // Extra flags passed after "mcp" (e.g. --tools=search).
	DryRun       bool
	Force        bool
	ProjectScope bool // Write workspace-local config where supported (.mcp.json, .cursor/mcp.json, .vscode/mcp.json).

	// Test/override hooks.
	HomeDir    string
	WorkDir    string
	ConfigPath string
	GOOS       string
}

// ConfigureResult describes the outcome of Configure.
type ConfigureResult struct {
	Client     ConfigureClient `json:"client"`
	ConfigPath string          `json:"config_path"`
	Content    string          `json:"content"`
	DryRun     bool            `json:"dry_run"`
	Existed    bool            `json:"existed"`
	Updated    bool            `json:"updated"`
}

// ParseConfigureClient validates a client target name.
func ParseConfigureClient(raw string) (ConfigureClient, error) {
	c := ConfigureClient(strings.ToLower(strings.TrimSpace(raw)))
	for _, s := range SupportedConfigureClients {
		if c == s {
			return c, nil
		}
	}
	names := make([]string, len(SupportedConfigureClients))
	for i, s := range SupportedConfigureClients {
		names[i] = string(s)
	}
	return "", fmt.Errorf("unsupported client %q (supported: %s)", raw, strings.Join(names, ", "))
}

// ResolveConfigPath returns the config file path for the given client and options.
func ResolveConfigPath(opts ConfigureOptions) (string, error) {
	if opts.ConfigPath != "" {
		return opts.ConfigPath, nil
	}
	goos := opts.GOOS
	if goos == "" {
		goos = runtime.GOOS
	}
	home := opts.HomeDir
	if home == "" {
		var err error
		home, err = os.UserHomeDir()
		if err != nil {
			return "", fmt.Errorf("resolve home directory: %w", err)
		}
	}
	cwd := opts.WorkDir
	if cwd == "" {
		var err error
		cwd, err = os.Getwd()
		if err != nil {
			return "", fmt.Errorf("resolve working directory: %w", err)
		}
	}

	switch opts.Client {
	case ClientClaudeCode:
		if opts.ProjectScope {
			return filepath.Join(cwd, ".mcp.json"), nil
		}
		return filepath.Join(home, ".claude.json"), nil
	case ClientCodex:
		if opts.ProjectScope {
			return filepath.Join(cwd, ".codex", "config.toml"), nil
		}
		return filepath.Join(home, ".codex", "config.toml"), nil
	case ClientCursor:
		if opts.ProjectScope {
			return filepath.Join(cwd, ".cursor", "mcp.json"), nil
		}
		return filepath.Join(home, ".cursor", "mcp.json"), nil
	case ClientClaudeDesktop:
		switch goos {
		case "darwin":
			return filepath.Join(home, "Library", "Application Support", "Claude", "claude_desktop_config.json"), nil
		case "windows":
			appData := os.Getenv("APPDATA")
			if appData == "" {
				appData = filepath.Join(home, "AppData", "Roaming")
			}
			return filepath.Join(appData, "Claude", "claude_desktop_config.json"), nil
		default:
			xdg := os.Getenv("XDG_CONFIG_HOME")
			if xdg == "" {
				xdg = filepath.Join(home, ".config")
			}
			return filepath.Join(xdg, "Claude", "claude_desktop_config.json"), nil
		}
	case ClientVSCode:
		return filepath.Join(cwd, ".vscode", "mcp.json"), nil
	default:
		return "", fmt.Errorf("unsupported client %q", opts.Client)
	}
}

// Configure merges a `mercury` MCP server entry into the target client's config file.
// It never overwrites an existing `mercury` entry unless opts.Force is true.
func Configure(opts ConfigureOptions) (ConfigureResult, error) {
	if _, err := ParseConfigureClient(string(opts.Client)); err != nil {
		return ConfigureResult{}, err
	}
	cfgPath, err := ResolveConfigPath(opts)
	if err != nil {
		return ConfigureResult{}, err
	}
	command := strings.TrimSpace(opts.Command)
	if command == "" {
		command = "mercury"
	}
	args := append([]string{"mcp"}, opts.ExtraArgs...)

	var existing []byte
	existed := false
	data, readErr := os.ReadFile(cfgPath)
	if readErr == nil {
		existing = data
		existed = true
	} else if !errors.Is(readErr, os.ErrNotExist) {
		return ConfigureResult{}, fmt.Errorf("read %s: %w", cfgPath, readErr)
	}

	var nextContent string
	switch opts.Client {
	case ClientCodex:
		nextContent, err = mergeCodexTOML(string(existing), command, args, opts.Force)
	case ClientVSCode:
		nextContent, err = mergeJSONConfig(existing, "servers", map[string]any{
			"type":    "stdio",
			"command": command,
			"args":    args,
		}, opts.Force)
	case ClientClaudeCode:
		nextContent, err = mergeJSONConfig(existing, "mcpServers", map[string]any{
			"type":    "stdio",
			"command": command,
			"args":    args,
		}, opts.Force)
	default:
		nextContent, err = mergeJSONConfig(existing, "mcpServers", map[string]any{
			"command": command,
			"args":    args,
		}, opts.Force)
	}
	if err != nil {
		return ConfigureResult{
			Client:     opts.Client,
			ConfigPath: cfgPath,
			DryRun:     opts.DryRun,
			Existed:    existed,
		}, err
	}

	res := ConfigureResult{
		Client:     opts.Client,
		ConfigPath: cfgPath,
		Content:    nextContent,
		DryRun:     opts.DryRun,
		Existed:    existed,
		Updated:    !opts.DryRun,
	}
	if opts.DryRun {
		return res, nil
	}

	if err := os.MkdirAll(filepath.Dir(cfgPath), 0o755); err != nil {
		return ConfigureResult{}, fmt.Errorf("create directory for %s: %w", cfgPath, err)
	}
	if err := os.WriteFile(cfgPath, []byte(nextContent), 0o644); err != nil {
		return ConfigureResult{}, fmt.Errorf("write %s: %w", cfgPath, err)
	}
	return res, nil
}

func mergeJSONConfig(existing []byte, topKey string, entry map[string]any, force bool) (string, error) {
	root := make(map[string]any)
	trimmed := strings.TrimSpace(string(existing))
	if trimmed != "" {
		if err := json.Unmarshal([]byte(trimmed), &root); err != nil {
			return "", fmt.Errorf("parse existing JSON config: %w", err)
		}
	}

	var servers map[string]any
	if rawServers, ok := root[topKey]; ok && rawServers != nil {
		m, ok := rawServers.(map[string]any)
		if !ok {
			return "", fmt.Errorf("existing %q field is not a JSON object", topKey)
		}
		servers = m
	} else {
		servers = make(map[string]any)
		root[topKey] = servers
	}

	if _, exists := servers["mercury"]; exists && !force {
		return "", fmt.Errorf("an existing %s.mercury entry already exists; re-run with --force to overwrite it", topKey)
	}
	servers["mercury"] = entry

	out, err := json.MarshalIndent(root, "", "  ")
	if err != nil {
		return "", err
	}
	return string(out) + "\n", nil
}

func mergeCodexTOML(existing, command string, args []string, force bool) (string, error) {
	lines := strings.Split(strings.ReplaceAll(existing, "\r\n", "\n"), "\n")
	if len(lines) == 1 && lines[0] == "" {
		lines = nil
	}

	header := "[mcp_servers.mercury]"
	startIdx := -1
	endIdx := len(lines)
	for i, line := range lines {
		trim := strings.TrimSpace(line)
		if trim == header {
			startIdx = i
			for j := i + 1; j < len(lines); j++ {
				t := strings.TrimSpace(lines[j])
				if strings.HasPrefix(t, "[") && !strings.HasPrefix(t, "[mcp_servers.mercury.") {
					endIdx = j
					break
				}
			}
			break
		}
	}

	if startIdx >= 0 && !force {
		return "", fmt.Errorf("an existing [mcp_servers.mercury] section already exists; re-run with --force to overwrite it")
	}

	quotedArgs := make([]string, len(args))
	for i, a := range args {
		b, _ := json.Marshal(a)
		quotedArgs[i] = string(b)
	}
	cmdJSON, _ := json.Marshal(command)
	section := []string{
		header,
		fmt.Sprintf("command = %s", string(cmdJSON)),
		fmt.Sprintf("args = [%s]", strings.Join(quotedArgs, ", ")),
	}

	var out []string
	if startIdx >= 0 {
		out = append(out, lines[:startIdx]...)
		out = append(out, section...)
		if endIdx < len(lines) {
			if len(out) > 0 && strings.TrimSpace(out[len(out)-1]) != "" {
				out = append(out, "")
			}
			out = append(out, lines[endIdx:]...)
		}
	} else {
		// Trim trailing empty lines before appending cleanly.
		for len(lines) > 0 && strings.TrimSpace(lines[len(lines)-1]) == "" {
			lines = lines[:len(lines)-1]
		}
		out = append(out, lines...)
		if len(out) > 0 {
			out = append(out, "")
		}
		out = append(out, section...)
	}

	return strings.TrimRight(strings.Join(out, "\n"), "\n") + "\n", nil
}
