# Mercury project guide (GEMINI.md)

This is a Mercury game project, open in the Mercury editor, which runs a local gRPC server so Gemini CLI can inspect and change the project using the `mercury` CLI. This guide was generated from the live project; it is not a file in the project.

## Using `mercury` from Gemini CLI

Verify the editor connection from your terminal:

```sh
mercury editor state
```

`mercury` automatically discovers any running Mercury Editor matching your working directory via its per-process instance file (`~/.config/mercury/instances/<pid>.json`).

- Server endpoint: `{{url}}`
- Edits: {{edits}}
- Pass `--json` to any `mercury` command for raw JSON output, and `--project <name|path>` or `--pid <pid>` on `mercury editor` if multiple editors are open.
