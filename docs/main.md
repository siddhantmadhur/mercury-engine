# Mercury Engine {#mainpage}

@htmlonly
<div class="m-home">
  <div class="m-container m-home-wrap">
    <div class="m-home-head">
      <div>
        <h1 class="m-home-title">Mercury Documentation</h1>
        <p class="m-home-sub">Guides and C++ API reference. Press <code>/</code> to search symbols.</p>
      </div>
      <div class="m-home-actions">
        <a class="m-btn m-btn-primary" href="getting_started.html">Quickstart <span class="m-arrow">&rarr;</span></a>
        <a class="m-btn m-btn-ghost" href="annotated.html">C++ API <span class="m-arrow">&rarr;</span></a>
      </div>
    </div>

    <section class="m-home-group" id="landing_docs">
      <div class="m-label"><span>01 — Guides</span><span>Documentation</span></div>
      <ul class="m-doc-list">
        <li>
          <a href="getting_started.html">
            <span class="m-index">01</span>
            <span class="m-doc-title">Quickstart</span>
            <span class="m-doc-body">Install via <code>mercury update</code>, create a project, and run a C++ Behaviour.</span>
            <span class="m-arrow">&rarr;</span>
          </a>
        </li>
        <li>
          <a href="cli_guide.html">
            <span class="m-index">02</span>
            <span class="m-doc-title">CLI</span>
            <span class="m-doc-body">SDKs, <code>mercury build</code>, gRPC editor commands, agents, and packaging.</span>
            <span class="m-arrow">&rarr;</span>
          </a>
        </li>
        <li>
          <a href="editor_guide.html">
            <span class="m-index">03</span>
            <span class="m-doc-title">Editor</span>
            <span class="m-doc-body">Panels, viewport controls, UI Builder, Input Actions, VCS, and Play.</span>
            <span class="m-arrow">&rarr;</span>
          </a>
        </li>
        <li>
          <a href="scripting_guide.html">
            <span class="m-index">04</span>
            <span class="m-doc-title">C++ &amp; Scripting</span>
            <span class="m-doc-body">Behaviours, systems, reflection, UI Toolkit, extensions, and file formats.</span>
            <span class="m-arrow">&rarr;</span>
          </a>
        </li>
        <li>
          <a href="audio_backends.html">
            <span class="m-index">05</span>
            <span class="m-doc-title">Audio</span>
            <span class="m-doc-body">AudioSystem, miniaudio and null backends, mix buses, and custom plugins.</span>
            <span class="m-arrow">&rarr;</span>
          </a>
        </li>
      </ul>
    </section>

    <section class="m-home-group" id="landing_api">
      <div class="m-label"><span>02 — C++ API Reference</span><span>Headers</span></div>
      <ul class="m-api-grid">
        <li class="m-api-card"><a href="annotated.html"><span>Classes</span><span class="m-arrow">&rarr;</span></a></li>
        <li class="m-api-card"><a href="namespaces.html"><span>Namespaces</span><span class="m-arrow">&rarr;</span></a></li>
        <li class="m-api-card"><a href="hierarchy.html"><span>Hierarchy</span><span class="m-arrow">&rarr;</span></a></li>
        <li class="m-api-card"><a href="files.html"><span>Files</span><span class="m-arrow">&rarr;</span></a></li>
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
    </section>
  </div>
</div>
@endhtmlonly
