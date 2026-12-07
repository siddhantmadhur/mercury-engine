// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Pure-Go protobuf + gRPC code generator using protocompile and the local
// protoc-gen-go / protoc-gen-go-grpc plugins, avoiding any dependency on the
// C++ protoc binary.
package main

import (
	"bytes"
	"context"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"

	"github.com/bufbuild/protocompile"
	"google.golang.org/protobuf/proto"
	"google.golang.org/protobuf/reflect/protodesc"
	"google.golang.org/protobuf/reflect/protoreflect"
	"google.golang.org/protobuf/types/descriptorpb"
	"google.golang.org/protobuf/types/pluginpb"
)

func main() {
	if err := run(); err != nil {
		fmt.Fprintf(os.Stderr, "genproto: %v\n", err)
		os.Exit(1)
	}
}

func run() error {
	protoDir := "proto"
	genDir := "gen"
	protoFile := "mercury_editor.proto"

	compiler := protocompile.Compiler{
		Resolver: protocompile.WithStandardImports(&protocompile.SourceResolver{
			ImportPaths: []string{protoDir},
		}),
	}

	files, err := compiler.Compile(context.Background(), protoFile)
	if err != nil {
		return fmt.Errorf("compile %s: %w", protoFile, err)
	}

	var fdps []*descriptorpb.FileDescriptorProto
	seen := make(map[string]bool)
	var collect func(f protoreflect.FileDescriptor)
	collect = func(f protoreflect.FileDescriptor) {
		if seen[f.Path()] {
			return
		}
		seen[f.Path()] = true
		for i := 0; i < f.Imports().Len(); i++ {
			collect(f.Imports().Get(i).FileDescriptor)
		}
		fdps = append(fdps, protodesc.ToFileDescriptorProto(f))
	}
	for _, f := range files {
		collect(f)
	}

	req := &pluginpb.CodeGeneratorRequest{
		FileToGenerate: []string{protoFile},
		ProtoFile:      fdps,
		CompilerVersion: &pluginpb.Version{
			Major: proto.Int32(4),
			Minor: proto.Int32(0),
			Patch: proto.Int32(0),
		},
	}

	params := "paths=source_relative"
	req.Parameter = &params

	reqBytes, err := proto.Marshal(req)
	if err != nil {
		return fmt.Errorf("marshal request: %w", err)
	}

	for _, plugin := range []string{"protoc-gen-go", "protoc-gen-go-grpc"} {
		bin, err := findPlugin(plugin)
		if err != nil {
			return err
		}
		cmd := exec.Command(bin)
		cmd.Stdin = bytes.NewReader(reqBytes)
		var stdout, stderr bytes.Buffer
		cmd.Stdout = &stdout
		cmd.Stderr = &stderr
		if err := cmd.Run(); err != nil {
			return fmt.Errorf("%s failed: %w\n%s", plugin, err, stderr.String())
		}

		var resp pluginpb.CodeGeneratorResponse
		if err := proto.Unmarshal(stdout.Bytes(), &resp); err != nil {
			return fmt.Errorf("unmarshal %s response: %w", plugin, err)
		}
		if resp.Error != nil && *resp.Error != "" {
			return fmt.Errorf("%s error: %s", plugin, *resp.Error)
		}

		for _, f := range resp.File {
			if f.Name == nil || f.Content == nil {
				continue
			}
			// Place under gen/mercury/rpc/v1/ matching go_package.
			base := filepath.Base(*f.Name)
			outPath := filepath.Join(genDir, "mercury", "rpc", "v1", base)
			if err := os.MkdirAll(filepath.Dir(outPath), 0o755); err != nil {
				return err
			}
			if err := os.WriteFile(outPath, []byte(*f.Content), 0o644); err != nil {
				return err
			}
			fmt.Printf("generated %s\n", outPath)
		}
	}
	return nil
}

func findPlugin(name string) (string, error) {
	if p, err := exec.LookPath(name); err == nil {
		return p, nil
	}
	if home, err := os.UserHomeDir(); err == nil {
		candidate := filepath.Join(home, "go", "bin", name)
		if _, err := os.Stat(candidate); err == nil {
			return candidate, nil
		}
	}
	return "", fmt.Errorf("could not find %s on PATH or in ~/go/bin", name)
}
