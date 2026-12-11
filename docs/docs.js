(() => {
  'use strict';

  // Mark the active navigation item using aria-current="page".
  const page = (window.location.pathname.split('/').pop() || 'index.html').toLowerCase();
  const navLinks = document.querySelectorAll('.m-nav-links a[data-nav]');
  const apiClassPages = /^(class|struct|union|annotated|hierarchy|classes|functions)/.test(page);
  const apiNsPages = /^(namespace|namespacemembers)/.test(page);
  const apiFilePages = /^(files|globals|dir_|.*_8(h|cc|cpp|hpp)\.html)/.test(page);

  navLinks.forEach((link) => {
    const target = (link.getAttribute('data-nav') || '').toLowerCase();
    const isMatch =
      target === page ||
      (target === 'annotated.html' && apiClassPages) ||
      (target === 'namespaces.html' && apiNsPages) ||
      (target === 'files.html' && apiFilePages);
    if (isMatch) {
      link.setAttribute('aria-current', 'page');
    }
  });

  // Responsive navigation layout: switch between inline wide nav and native
  // popover menu based on available width, without hard-coded text widths.
  const header = document.getElementById('m-nav');
  const inner = header ? header.querySelector('.m-nav-inner') : null;
  const menu = document.getElementById('m-site-menu');
  const menuBtn = header ? header.querySelector('.m-menu-btn') : null;

  const hasNativePopover =
    typeof HTMLElement !== 'undefined' &&
    Object.prototype.hasOwnProperty.call(HTMLElement.prototype, 'popover');

  let lastHeaderWidth = 0;

  function syncNavLayout() {
    if (!header || !inner || !menu) return;
    const width = header.clientWidth;
    const wasWide = header.classList.contains('is-wide');
    if (!wasWide && width <= lastHeaderWidth && lastHeaderWidth > 0) {
      return;
    }
    lastHeaderWidth = width;

    const wasOpen = !wasWide && hasNativePopover && menu.matches(':popover-open');
    header.classList.add('is-measuring');
    header.classList.add('is-wide');
    menu.removeAttribute('popover');

    const fits = inner.scrollWidth <= inner.clientWidth + 1 && width >= 960;
    if (!fits) {
      header.classList.remove('is-wide');
      menu.setAttribute('popover', 'auto');
      if (wasOpen && hasNativePopover) {
        try {
          menu.showPopover();
        } catch (_) {}
      }
    }

    requestAnimationFrame(() => {
      header.classList.remove('is-measuring');
    });
  }

  if (header && inner && menu) {
    // Minimal fallback for browsers lacking the Popover API.
    if (!hasNativePopover && menuBtn) {
      menuBtn.addEventListener('click', () => {
        const open = menu.classList.toggle('is-fallback-open');
        menuBtn.setAttribute('aria-expanded', String(open));
      });
      document.addEventListener('click', (ev) => {
        if (!menu.classList.contains('is-fallback-open')) return;
        if (!header.contains(ev.target)) {
          menu.classList.remove('is-fallback-open');
          menuBtn.setAttribute('aria-expanded', 'false');
        }
      });
      document.addEventListener('keydown', (ev) => {
        if (ev.key === 'Escape' && menu.classList.contains('is-fallback-open')) {
          menu.classList.remove('is-fallback-open');
          menuBtn.setAttribute('aria-expanded', 'false');
          menuBtn.focus();
        }
      });
    }

    syncNavLayout();
    if (typeof ResizeObserver !== 'undefined') {
      const ro = new ResizeObserver(() => syncNavLayout());
      ro.observe(header);
    } else {
      window.addEventListener('resize', syncNavLayout);
    }
  }

  // Copy buttons for CLI install command blocks (matching CopyCommand.astro).
  document.querySelectorAll('.m-copy-btn[data-copy]').forEach((btn) => {
    btn.addEventListener('click', async () => {
      const text = btn.getAttribute('data-copy') || '';
      try {
        await navigator.clipboard.writeText(text);
        btn.textContent = 'Copied';
      } catch (_) {
        btn.textContent = 'Select & copy';
      }
      setTimeout(() => {
        btn.textContent = 'Copy';
      }, 1600);
    });
  });

  // Wrap wide Doxygen tables in keyboard-scrollable regions for accessibility.
  document.querySelectorAll('.contents table.markdownTable, .contents table.doxtable').forEach((tbl) => {
    if (tbl.closest('.m-table-wrap')) return;
    const wrap = document.createElement('div');
    wrap.className = 'm-table-wrap';
    wrap.setAttribute('tabindex', '0');
    wrap.setAttribute('role', 'region');
    wrap.setAttribute('aria-label', 'Scrollable table');
    tbl.parentNode.insertBefore(wrap, tbl);
    wrap.appendChild(tbl);
  });

  // Focus Doxygen search box with "/" shortcut when not typing in an input.
  const searchInput = document.getElementById('MSearchField');
  if (searchInput) {
    searchInput.setAttribute('placeholder', 'Search docs ( / )');
    document.addEventListener('keydown', (ev) => {
      if (ev.key !== '/' || ev.metaKey || ev.ctrlKey || ev.altKey) return;
      const tag = document.activeElement ? document.activeElement.tagName : '';
      if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT' ||
          (document.activeElement && document.activeElement.isContentEditable)) {
        return;
      }
      ev.preventDefault();
      searchInput.focus();
      searchInput.select();
    });
  }
})();
