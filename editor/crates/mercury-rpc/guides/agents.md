# Mercury project guide (AGENTS.md)

This is a Mercury game project, open in the Mercury editor, which runs a local gRPC server so the `mercury` CLI (and AI agents invoking it) can inspect and change the project. This guide was generated from the live project; it is not a file in the project.

## Connecting with `mercury`

- Run `mercury editor list` to list running Mercury Editor instances, or run `mercury editor state` directly from the project folder (the CLI auto-matches your working directory to the open editor).
- Server endpoint: `{{url}}`
- Edits: {{edits}}
- Pass `--json` to any `mercury` command for machine-readable JSON output, or `--project <name|path>` / `--pid <pid>` on `mercury editor` when multiple editors are open.
