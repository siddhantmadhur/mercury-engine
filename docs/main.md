# Mercury Engine {#mainpage}

@htmlonly
<div class="m-home">
  <!-- ============ HERO ============ -->
  <section class="m-hero">
    <div class="m-container">
      <p class="m-eyebrow">Documentation · C++20 · Vulkan 1.3 · Jolt Physics</p>
      <h1 class="m-display">Mercury<br />Documentation.</h1>
      <div class="m-hero-row">
        <p class="m-lede">
          Guides for the CLI, desktop editor, and C++ gameplay API, alongside the full class and
          header reference generated from the engine source.
        </p>
        <div class="m-hero-actions">
          <a class="m-btn m-btn-primary" href="getting_started.html">Quickstart <span class="m-arrow">&rarr;</span></a>
          <a class="m-btn m-btn-ghost" href="annotated.html">C++ API Reference <span class="m-arrow">&rarr;</span></a>
        </div>
      </div>
      <div class="m-hero-install">
        <div class="m-copy-command">
          <span class="m-copy-prompt" aria-hidden="true">$</span>
          <code>curl -fsSL https://smadhur.dev/mercury/install.sh | bash</code>
          <button type="button" class="m-copy-btn" data-copy="curl -fsSL https://smadhur.dev/mercury/install.sh | bash" aria-label="Copy install command">Copy</button>
        </div>
        <span class="m-install-note">macOS (Apple Silicon) and Linux x86_64</span>
      </div>
    </div>

    <div class="m-container">
      <dl class="m-specs">
        <div class="m-spec">
          <dt>C++20</dt>
          <dd>Engine and gameplay code</dd>
        </div>
        <div class="m-spec">
          <dt>Vulkan 1.3</dt>
          <dd>Filament PBR renderer</dd>
        </div>
        <div class="m-spec">
          <dt>Jolt</dt>
          <dd>Fixed-step rigid-body physics</dd>
        </div>
        <div class="m-spec">
          <dt>MPL-2.0</dt>
          <dd>Open-source license</dd>
        </div>
      </dl>
    </div>
  </section>

  <!-- ============ 01 — GUIDES ============ -->
  <section class="m-section m-light" id="landing_docs">
    <div class="m-container">
      <div class="m-label"><span>01 — Guides</span><span>Start here</span></div>
      <div class="m-split-head">
        <h2 class="m-headline">Read the guides.</h2>
        <p class="m-lede">
          Install the toolchain, create a project, write C++ behaviours and systems, and ship
          standalone builds for macOS, Linux, or Web.
        </p>
      </div>
      <ul class="m-doc-list">
        <li>
          <a href="getting_started.html">
            <span class="m-index">01</span>
            <span class="m-doc-title">Quickstart</span>
            <span class="m-doc-body">Install the CLI, Editor, and SDK with <code>mercury update</code>, create a project, and attach a C++ Behaviour.</span>
            <span class="m-arrow">&rarr;</span>
          </a>
        </li>
        <li>
          <a href="cli_guide.html">
            <span class="m-index">02</span>
            <span class="m-doc-title">CLI Guide</span>
            <span class="m-doc-body">Machine setup, SDK management, local dev installs, gRPC editor control, and packaging.</span>
            <span class="m-arrow">&rarr;</span>
          </a>
        </li>
        <li>
          <a href="editor_guide.html">
            <span class="m-index">03</span>
            <span class="m-doc-title">Editor Guide</span>
            <span class="m-doc-body">Workspace panels, viewport controls, UI Builder, Input Actions, VCS, and Play.</span>
            <span class="m-arrow">&rarr;</span>
          </a>
        </li>
        <li>
          <a href="scripting_guide.html">
            <span class="m-index">04</span>
            <span class="m-doc-title">C++ &amp; Scripting Guide</span>
            <span class="m-doc-body">Behaviours, systems, reflection, EventBus, UI Toolkit, editor extensions, and file formats.</span>
            <span class="m-arrow">&rarr;</span>
          </a>
        </li>
        <li>
          <a href="audio_backends.html">
            <span class="m-index">05</span>
            <span class="m-doc-title">Audio Architecture</span>
            <span class="m-doc-body">AudioSystem, miniaudio and null backends, mix buses, snapshots, and custom backends.</span>
            <span class="m-arrow">&rarr;</span>
          </a>
        </li>
      </ul>
    </div>
  </section>

  <!-- ============ 02 — C++ API REFERENCE ============ -->
  <section class="m-section" id="landing_api">
    <div class="m-container">
      <div class="m-label"><span>02 — C++ API Reference</span><span>Generated from headers</span></div>
      <div class="m-split-head">
        <h2 class="m-headline">Browse the SDK.</h2>
        <p class="m-lede">
          Every namespace, class, struct, and header exposed under <code>mercury/</code> and
          <code>editor/</code>. Press <code>/</code> on any page to search symbols.
        </p>
      </div>
      <ul class="m-api-grid">
        <li class="m-api-card">
          <a href="annotated.html">
            <span class="m-index">01</span>
            <h3>Classes <span class="m-arrow">&rarr;</span></h3>
            <p>All classes, structs, and public member signatures in the engine and editor SDK.</p>
          </a>
        </li>
        <li class="m-api-card">
          <a href="namespaces.html">
            <span class="m-index">02</span>
            <h3>Namespaces <span class="m-arrow">&rarr;</span></h3>
            <p>Top-level Mercury, UI, mtext, os, and EditorUI namespaces and free functions.</p>
          </a>
        </li>
        <li class="m-api-card">
          <a href="hierarchy.html">
            <span class="m-index">03</span>
            <h3>Hierarchy <span class="m-arrow">&rarr;</span></h3>
            <p>Inheritance tree for scenes, applications, behaviours, systems, and UI controls.</p>
          </a>
        </li>
        <li class="m-api-card">
          <a href="files.html">
            <span class="m-index">04</span>
            <h3>Header Files <span class="m-arrow">&rarr;</span></h3>
            <p>Directory tree of public C++ headers, macros, and compile-time configuration.</p>
          </a>
        </li>
      </ul>

      <div class="m-entrypoints">
        <h3 class="m-sub-label">Common Entry Points</h3>
        <div class="m-entry-links">
@endhtmlonly
@ref Mercury::Behaviour
@ref Mercury::System
@ref Mercury::MapScene
@ref Mercury::Application
@ref Mercury::Project
@ref Mercury::EventBus
@ref Mercury::UserStorage
@ref Mercury::EditorUI::EditorExtension
@htmlonly
        </div>
      </div>
    </div>
  </section>

  <!-- ============ 03 — CLI & AGENTS ============ -->
  <section class="m-section m-light" id="landing_ai">
    <div class="m-container">
      <div class="m-label"><span>03 — CLI &amp; Agents</span><span>gRPC · JSON</span></div>
      <div class="m-cli-grid">
        <div class="m-cli-copy">
          <h2 class="m-headline">Script the editor<br />from the terminal.</h2>
          <p class="m-lede">
            <code>mercury</code> sets up build dependencies, manages SDK versions, opens the editor,
            and controls a running editor over a local, authenticated gRPC socket. Pass
            <code>--json</code> to any command for structured output.
          </p>
          <a class="m-btn m-btn-ghost" href="cli_guide.html">CLI Guide <span class="m-arrow">&rarr;</span></a>
        </div>
        <div class="m-terminal">
          <div class="m-terminal-bar">
            <span></span><span></span><span></span>
            <em>~/games/pong</em>
          </div>
          <pre><code><span class="m-ps">$ </span>mercury update --component all
<span class="m-note"># install prebuilt Editor and SDK (no engine source needed)</span>
<span class="m-ps">$ </span>mercury editor my_game/my_game.mproj -d
<span class="m-note"># open a project in the editor</span>
<span class="m-ps">$ </span>mercury editor scene find --name 'Ball*'
<span class="m-note"># inspect nodes in the open map</span>
<span class="m-ps">$ </span>mercury editor build
<span class="m-note"># compile C++ scripts and refresh schemas</span>
<span class="m-ps">$ </span>mercury editor play inspect --frames 60
<span class="m-note"># run a headless playtest and dump state</span>
<span class="m-ps">$ </span>mercury editor package --target macos --zip
<span class="m-note"># build a release bundle</span></code></pre>
        </div>
      </div>

      <div class="m-agents">
        <div class="m-agents-head">
          <h3>Using coding agents.</h3>
          <p>
            Tools such as Claude Code, Codex, Gemini CLI, and Cursor can work on a Mercury project
            by invoking <code>mercury</code> commands against a running editor.
          </p>
        </div>
        <div class="m-agents-steps">
          <div>
            <span class="m-index">A</span>
            <h4>Write project guides</h4>
            <code class="m-code-block">mercury editor guides --write .</code>
            <p>
              Generates <code>AGENTS.md</code>, <code>CLAUDE.md</code>, and <code>GEMINI.md</code>
              from the open project with the editor endpoint, tool list, and current maps and scripts.
            </p>
          </div>
          <div>
            <span class="m-index">B</span>
            <h4>Query SDK context</h4>
            <code class="m-code-block">mercury editor api search Behaviour</code>
            <p>
              Search SDK headers, read <code>mercury://project/structure</code>, or list every tool
              and JSON schema with <code>mercury editor tools</code>.
            </p>
          </div>
          <div>
            <span class="m-index">C</span>
            <h4>Control write access</h4>
            <p>
              Scene edits over gRPC are gated by the editor's Access Mode. Switch between
              <strong>Read-Only</strong> and <strong>Allow Scene Edits</strong> in
              <strong>File &gt; Preferences &gt; CLI / gRPC</strong>.
            </p>
          </div>
        </div>
      </div>
    </div>
  </section>

  <!-- ============ 04 — PLATFORMS ============ -->
  <section class="m-section" id="landing_platforms">
    <div class="m-container">
      <div class="m-label"><span>04 — Platforms</span><span>Supported targets</span></div>
      <div class="m-split-head">
        <h2 class="m-headline">Platforms and source.</h2>
        <p class="m-lede">
          Source lives at
          <a href="https://git.smadhur.dev/mercury/mercury">git.smadhur.dev/mercury/mercury</a>
          with a mirror on
          <a href="https://github.com/siddhantmadhur/mercury-engine">GitHub</a> under MPL-2.0.
          Desktop rendering requires a Vulkan 1.3 GPU and driver.
        </p>
      </div>
      <div class="m-table-wrap" tabindex="0" role="region" aria-label="Supported platforms">
        <table class="m-arch-table">
          <thead>
            <tr>
              <th>Platform</th>
              <th>Requirements</th>
              <th>Renderer</th>
              <th>Ships as</th>
            </tr>
          </thead>
          <tbody>
            <tr>
              <td>macOS</td>
              <td class="m-muted">Apple Silicon, macOS 26+</td>
              <td>Vulkan via MoltenVK</td>
              <td class="m-muted">CLI, Editor, SDK, .app bundles</td>
            </tr>
            <tr>
              <td>Linux</td>
              <td class="m-muted">x86_64, X11 and Wayland</td>
              <td>Vulkan 1.3</td>
              <td class="m-muted">CLI, Editor, SDK, tarballs</td>
            </tr>
            <tr>
              <td>Web</td>
              <td class="m-muted">Export target</td>
              <td>WebGL / Emscripten</td>
              <td class="m-muted">mercury editor package --target web</td>
            </tr>
          </tbody>
        </table>
      </div>
    </div>
  </section>
</div>
@endhtmlonly
