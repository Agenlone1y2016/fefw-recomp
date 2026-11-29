import { getCurrentWebview } from '@tauri-apps/api/webview';
import { api, esc, icon, refreshIcons, errText, toast } from '../util.js';
import { t } from '../i18n.js';

function formatBytes(bytes) {
  if (!Number.isFinite(bytes) || bytes < 1024) return `${bytes || 0} B`;
  const kb = bytes / 1024;
  if (kb < 1024) return `${kb < 10 ? kb.toFixed(1) : Math.round(kb)} KB`;
  const mb = kb / 1024;
  if (mb < 1024) return `${mb < 10 ? mb.toFixed(1) : Math.round(mb)} MB`;
  const gb = mb / 1024;
  return `${gb.toFixed(2)} GB`;
}

function conflictCount(groups) {
  return groups.reduce((sum, g) => sum + g.total_files, 0);
}

export async function render(el, ctx) {
  const visit = el.dataset.visit;
  const isActive = () => el.dataset.visit === visit;

  let snap = await api('list_mods');
  if (!isActive()) return;
  let query = '';
  let busy = false;
  let confirmDelete = null;
  let dragFolder = null;
  let dropActive = false;
  let installState = null; // { preview, items: [{ id, checked, target_name, replace_existing }] }
  let activeMenu = null;
  const openDetails = new Set();

  function closeMenu() {
    if (activeMenu) {
      activeMenu.remove();
      activeMenu = null;
    }
  }

  function openInstallMenu(anchor) {
    closeMenu();
    const menu = document.createElement('div');
    menu.className = 'pop-menu';
    menu.setAttribute('role', 'menu');
    menu.innerHTML = `
      <button type="button" class="nav-item" role="menuitem" data-pick="archive">${icon('file-archive')}<span>${esc(t('mods.install.fromArchive'))}</span></button>
      <button type="button" class="nav-item" role="menuitem" data-pick="folder">${icon('folder-open')}<span>${esc(t('mods.install.fromFolder'))}</span></button>
    `;
    document.body.appendChild(menu);
    refreshIcons();

    const r = anchor.getBoundingClientRect();
    const mw = menu.offsetWidth || 200;
    const left = Math.min(Math.max(8, r.right - mw), window.innerWidth - mw - 8);
    const top = Math.min(r.bottom + 6, window.innerHeight - menu.offsetHeight - 8);
    menu.style.left = `${left}px`;
    menu.style.top = `${top}px`;

    menu.querySelector('[data-pick="archive"]')?.addEventListener('click', () => {
      closeMenu();
      pickAndInspect('archive');
    });
    menu.querySelector('[data-pick="folder"]')?.addEventListener('click', () => {
      closeMenu();
      pickAndInspect('folder');
    });

    const onOutside = (ev) => {
      if (!menu.contains(ev.target) && ev.target !== anchor && !anchor.contains(ev.target)) {
        closeMenu();
        document.removeEventListener('pointerdown', onOutside, true);
      }
    };
    document.addEventListener('pointerdown', onOutside, true);
    activeMenu = menu;
  }

  async function pickAndInspect(kind) {
    if (busy) return;
    try {
      const path =
        kind === 'archive'
          ? await api('pick_mod_archive')
          : await api('pick_folder', { title: t('mods.install.pickFolderTitle'), start: null });
      if (!path || !isActive()) return;
      await inspectPath(path);
    } catch (e) {
      toast(errText(e), 'error');
    }
  }

  async function inspectPath(path) {
    if (busy || !isActive()) return;
    if (installState) {
      api('cancel_mod_install', { sessionId: installState.preview.session_id }).catch(() => {});
      installState = null;
    }
    busy = true;
    draw();
    try {
      const preview = await api('inspect_mod_source', { path });
      if (!isActive()) {
        api('cancel_mod_install', { sessionId: preview.session_id }).catch(() => {});
        return;
      }
      installState = {
        preview,
        items: preview.candidates.map((c) => ({
          id: c.id,
          checked: true,
          target_name: c.target_name,
          replace_existing: Boolean(c.existing_folder),
        })),
      };
    } catch (e) {
      toast(errText(e), 'error');
    } finally {
      busy = false;
      draw();
    }
  }

  function closeInstallModal(cancelBackend = true) {
    if (!installState) return;
    const sid = installState.preview.session_id;
    installState = null;
    if (cancelBackend) {
      api('cancel_mod_install', { sessionId: sid }).catch(() => {});
    }
    draw();
  }

  async function confirmInstall() {
    if (!installState || busy) return;
    const selections = installState.items
      .filter((it) => it.checked)
      .map((it) => ({ id: it.id, target_name: it.target_name, replace_existing: it.replace_existing }));
    if (selections.length === 0) {
      toast(t('mods.install.selectOne'), 'error');
      return;
    }
    const sid = installState.preview.session_id;
    busy = true;
    draw();
    try {
      const res = await api('install_staged_mods', { sessionId: sid, selections });
      installState = null;
      snap = res.snapshot;
      toast(
        t(res.installed === 1 ? 'mods.install.doneOne' : 'mods.install.doneMany', { count: res.installed }),
        'ok',
      );
    } catch (e) {
      // Cancel the session in case install_staged_mods rejected before consuming it (e.g. while setup runs).
      api('cancel_mod_install', { sessionId: sid }).catch(() => {});
      installState = null;
      toast(errText(e), 'error');
    } finally {
      busy = false;
      draw();
    }
  }

  // Native Tauri drag-and-drop listener for archives/folders dropped onto the Mods page.
  let unlistenDrop = null;
  getCurrentWebview()
    .onDragDropEvent((ev) => {
      if (!isActive()) {
        if (unlistenDrop) {
          unlistenDrop();
          unlistenDrop = null;
        }
        return;
      }
      if (dragFolder) return; // ignore internal card drag-to-reorder
      const type = ev.payload.type;
      if (type === 'enter' || type === 'over') {
        if (!dropActive) {
          dropActive = true;
          draw();
        }
      } else if (type === 'leave') {
        if (dropActive) {
          dropActive = false;
          draw();
        }
      } else if (type === 'drop') {
        dropActive = false;
        draw();
        const first = ev.payload.paths?.[0];
        if (first) inspectPath(first);
      }
    })
    .then((fn) => {
      if (!isActive()) fn();
      else unlistenDrop = fn;
    })
    .catch(() => {});

  function topLevelFolders() {
    return snap.mods.filter((m) => m.top_level).map((m) => m.folder);
  }

  function statusBadge(m) {
    if (m.sites_error) {
      return `<span class="badge danger">${icon('circle-alert')}<span>${esc(t('mods.status.invalidSites'))}</span></span>`;
    }
    if (m.needs_rebuild) {
      return `<span class="badge warn">${icon('triangle-alert')}<span>${esc(t('mods.status.needsRebuild'))}</span></span>`;
    }
    const lost = conflictCount(m.overridden_by);
    if (lost > 0) {
      return `<span class="badge warn">${icon('git-compare')}<span>${esc(t(lost === 1 ? 'mods.status.overriddenOne' : 'mods.status.overriddenMany', { count: lost }))}</span></span>`;
    }
    const won = conflictCount(m.overrides);
    if (won > 0) {
      return `<span class="badge">${icon('git-compare')}<span>${esc(t(won === 1 ? 'mods.status.overridesOne' : 'mods.status.overridesMany', { count: won }))}</span></span>`;
    }
    return '';
  }

  function typeBadges(m) {
    const out = [];
    if (m.has_romfs) out.push(`<span class="badge">${esc(t('mods.badge.romfs'))}</span>`);
    if (m.has_dll) {
      if (snap.dll_mods) {
        out.push(`<span class="badge accent">${esc(t('mods.badge.dll'))}</span>`);
      } else {
        out.push(`<span class="badge muted" title="${esc(t('mods.badge.dllOffTip'))}">${esc(t('mods.badge.dllOff'))}</span>`);
      }
    }
    if (m.has_patch) out.push(`<span class="badge">${esc(t('mods.badge.patch'))}</span>`);
    if (m.has_sites) out.push(`<span class="badge">${esc(t('mods.badge.sites'))}</span>`);
    return out.join('');
  }

  function candidateBadges(c) {
    const out = [];
    if (c.has_romfs) out.push(`<span class="badge">${esc(t('mods.badge.romfs'))}</span>`);
    if (c.has_dll) out.push(`<span class="badge accent">${esc(t('mods.badge.dll'))}</span>`);
    if (c.has_patch) out.push(`<span class="badge">${esc(t('mods.badge.patch'))}</span>`);
    if (c.has_sites) out.push(`<span class="badge">${esc(t('mods.badge.sites'))}</span>`);
    return out.join('');
  }

  function conflictBoxes(m) {
    const blocks = [];
    for (const g of m.overridden_by) {
      const extra = g.total_files - g.files.length;
      blocks.push(`
        <div class="mod-conflict-box">
          <div class="mod-conflict-title warn">${esc(t('mods.conflict.overriddenBy', { mod: g.mod_name }))}</div>
          <ul class="mod-conflict-files">
            ${g.files.map((f) => `<li>${esc(f)}</li>`).join('')}
            ${extra > 0 ? `<li class="dim">${esc(t('mods.conflict.more', { count: extra }))}</li>` : ''}
          </ul>
        </div>
      `);
    }
    for (const g of m.overrides) {
      const extra = g.total_files - g.files.length;
      blocks.push(`
        <div class="mod-conflict-box">
          <div class="mod-conflict-title">${esc(t('mods.conflict.overrides', { mod: g.mod_name }))}</div>
          <ul class="mod-conflict-files">
            ${g.files.map((f) => `<li>${esc(f)}</li>`).join('')}
            ${extra > 0 ? `<li class="dim">${esc(t('mods.conflict.more', { count: extra }))}</li>` : ''}
          </ul>
        </div>
      `);
    }
    return blocks.join('');
  }

  function modCard(m, topIdx, topCount, filtering) {
    const canReorder = m.top_level && !filtering && !busy && topCount > 1;
    const canUp = canReorder && topIdx > 0;
    const canDown = canReorder && topIdx < topCount - 1;
    const filesLabel = t(m.file_count === 1 ? 'mods.details.fileOne' : 'mods.details.fileMany', { count: m.file_count });
    const sizeLabel = formatBytes(m.size_bytes);
    const metaParts = [m.version ? (m.version.startsWith('v') ? m.version : `v${m.version}`) : null, m.author ? t('mods.details.byAuthor', { author: m.author }) : null].filter(Boolean);
    const hasDetailsContent = Boolean(m.description || metaParts.length || m.sites_error || m.overridden_by.length || m.overrides.length);
    const isConfirming = confirmDelete === m.folder;
    const isOpen = openDetails.has(m.folder);
    const folderNote = m.enabled ? `${m.folder}/` : `${m.folder}/ · ${t('mods.disabledTag')}`;
    const gripTitle = !m.top_level ? t('mods.reorderNestedHint') : filtering ? t('mods.reorderFilterHint') : t('mods.dragToReorder');

    return `
      <article class="mod-card ${m.enabled ? '' : 'disabled'} ${m.sites_error ? 'has-error' : ''}" data-folder="${esc(m.folder)}" ${canReorder ? 'draggable="true"' : ''}>
        <div class="mod-reorder">
          <button type="button" class="mod-reorder-btn" data-move="up" data-folder="${esc(m.folder)}" aria-label="${esc(t('mods.moveUp', { name: m.name }))}" title="${esc(t('mods.moveUp', { name: m.name }))}" ${canUp ? '' : 'disabled'}>
            ${icon('chevron-up')}
          </button>
          <span class="mod-grip ${canReorder ? '' : 'disabled'}" title="${esc(gripTitle)}" aria-hidden="true">${icon('grip-vertical')}</span>
          <button type="button" class="mod-reorder-btn" data-move="down" data-folder="${esc(m.folder)}" aria-label="${esc(t('mods.moveDown', { name: m.name }))}" title="${esc(t('mods.moveDown', { name: m.name }))}" ${canDown ? '' : 'disabled'}>
            ${icon('chevron-down')}
          </button>
        </div>

        <div class="mod-body">
          <div class="mod-top">
            <label class="mod-toggle">
              <input type="checkbox" data-toggle="${esc(m.folder)}" ${m.enabled ? 'checked' : ''} ${busy ? 'disabled' : ''}>
              <span class="mod-name" title="${esc(m.name)}">${esc(m.name)}</span>
            </label>

            <div class="mod-actions">
              ${statusBadge(m)}
              ${
                isConfirming
                  ? `<span class="mod-confirm">
                      <button type="button" class="btn sm danger" data-confirm-delete="${esc(m.folder)}" ${busy ? 'disabled' : ''}>${esc(t('mods.confirmDelete'))}</button>
                      <button type="button" class="btn sm" data-cancel-delete ${busy ? 'disabled' : ''}>${esc(t('common.cancel'))}</button>
                    </span>`
                  : `<button type="button" class="icon-btn" data-open-folder="${esc(m.folder)}" aria-label="${esc(t('mods.openModFolder'))}" title="${esc(t('mods.openModFolder'))}" ${busy ? 'disabled' : ''}>${icon('folder-open')}</button>
                     <button type="button" class="icon-btn danger" data-ask-delete="${esc(m.folder)}" aria-label="${esc(t('mods.deleteMod'))}" title="${esc(t('mods.deleteMod'))}" ${busy ? 'disabled' : ''}>${icon('trash-2')}</button>`
              }
            </div>
          </div>

          <div class="mod-badges">
            ${typeBadges(m)}
            <span class="mod-folder">${esc(folderNote)}</span>
          </div>

          <details class="mod-details" data-details="${esc(m.folder)}" ${isOpen ? 'open' : ''}>
            <summary>
              ${icon('chevron-right')}
              <span>${esc(t('mods.details.summary', { files: filesLabel, size: sizeLabel }))}</span>
            </summary>
            <div class="mod-details-body">
              ${m.sites_error ? `<div class="mod-error">${esc(m.sites_error)}</div>` : ''}
              ${m.description ? `<p>${esc(m.description)}</p>` : ''}
              ${metaParts.length ? `<p class="mono">${esc(metaParts.join(' · '))}</p>` : ''}
              ${conflictBoxes(m)}
              ${!hasDetailsContent ? `<p class="faint">${esc(t('mods.details.noExtra'))}</p>` : ''}
            </div>
          </details>
        </div>
      </article>
    `;
  }

  function existingFolderForStem(rawName) {
    const clean = rawName
      .trim()
      .replace(/^[_-]+/, '')
      .replace(/^(\d+[-_])+/, '')
      .toLowerCase();
    if (!clean) return null;
    for (const m of snap.mods) {
      if (!m.top_level) continue;
      const stem = m.folder
        .replace(/^[_-]+/, '')
        .replace(/^(\d+[-_])+/, '')
        .toLowerCase();
      if (stem === clean) return m.folder;
    }
    return null;
  }

  function installModalHtml() {
    if (!installState) return '';
    const { preview, items } = installState;
    const selectedCount = items.filter((it) => it.checked).length;
    return `
      <div class="modal-backdrop" id="install-backdrop" role="dialog" aria-modal="true" aria-label="${esc(t('mods.install.modalTitle', { source: preview.source_name }))}">
        <div class="card modal">
          <div class="card-head">
            <h2>${icon('file-plus')}${esc(t('mods.install.modalTitle', { source: preview.source_name }))}</h2>
          </div>

          ${
            preview.has_any_dll
              ? `<div class="banner warn">
                  ${icon('triangle-alert')}
                  <span>${esc(t('mods.install.dllWarning'))}</span>
                </div>`
              : ''
          }

          <div class="install-list">
            ${preview.candidates
              .map((c, idx) => {
                const it = items[idx];
                const filesLabel = t(c.file_count === 1 ? 'mods.details.fileOne' : 'mods.details.fileMany', { count: c.file_count });
                const sizeLabel = formatBytes(c.size_bytes);
                const existingMatch = existingFolderForStem(it.target_name);
                return `
                  <div class="install-item">
                    <div class="install-item-head">
                      <input type="checkbox" data-inst-check="${idx}" ${it.checked ? 'checked' : ''} ${busy ? 'disabled' : ''}>
                      <input type="text" data-inst-name="${idx}" value="${esc(it.target_name)}" aria-label="${esc(t('mods.install.folderNameLabel'))}" ${busy ? 'disabled' : ''}>
                    </div>
                    <div class="install-item-meta">
                      ${candidateBadges(c)}
                      <span>${esc(`${filesLabel} · ${sizeLabel}`)}</span>
                      ${c.version ? `<span class="mono">${esc(c.version.startsWith('v') ? c.version : `v${c.version}`)}</span>` : ''}
                      ${c.author ? `<span>${esc(t('mods.details.byAuthor', { author: c.author }))}</span>` : ''}
                    </div>
                    ${c.description ? `<p class="dim">${esc(c.description)}</p>` : ''}
                    ${
                      existingMatch
                        ? `<div class="install-replace">
                            <span class="badge warn">${icon('triangle-alert')}<span>${esc(t('mods.install.alreadyInstalled', { folder: existingMatch }))}</span></span>
                            <label class="switch">
                              <input type="checkbox" data-inst-replace="${idx}" ${it.replace_existing ? 'checked' : ''} ${busy ? 'disabled' : ''}>
                              <span class="switch-label">${esc(t('mods.install.replaceExisting'))}</span>
                            </label>
                          </div>`
                        : ''
                    }
                  </div>
                `;
              })
              .join('')}
          </div>

          <div class="row between">
            <span class="dim">${esc(t(selectedCount === 1 ? 'mods.install.selectedOne' : 'mods.install.selectedMany', { count: selectedCount }))}</span>
            <div class="row">
              <button type="button" class="btn" id="inst-cancel" ${busy ? 'disabled' : ''}>${esc(t('common.cancel'))}</button>
              <button type="button" class="btn primary" id="inst-confirm" ${busy || selectedCount === 0 ? 'disabled' : ''}>
                ${icon(busy ? 'loader-circle' : 'download', busy ? 'spin' : '')}
                ${esc(t('mods.install.confirm'))}
              </button>
            </div>
          </div>
        </div>
      </div>
    `;
  }

  function draw() {
    if (!isActive()) return;
    closeMenu();
    const q = query.trim().toLowerCase();
    const filtering = q.length > 0;
    const total = snap.mods.length;
    const enabledCount = snap.mods.filter((m) => m.enabled).length;
    const visible = filtering
      ? snap.mods.filter((m) => m.name.toLowerCase().includes(q) || m.folder.toLowerCase().includes(q))
      : snap.mods;
    const topOrder = topLevelFolders();
    const summaryText = t(total === 1 ? 'mods.summaryOne' : 'mods.summaryMany', { total, enabled: enabledCount });

    const activeEl = document.activeElement;
    const wasSearchFocused = activeEl?.id === 'mods-search';
    const wasInstNameIdx = activeEl?.dataset?.instName ?? null;
    const selStart = wasSearchFocused || wasInstNameIdx !== null ? activeEl.selectionStart : null;
    const selEnd = wasSearchFocused || wasInstNameIdx !== null ? activeEl.selectionEnd : null;

    el.innerHTML = `
      <div class="page">
        <header class="mods-head">
          <div class="hero">
            <h1>${esc(t('mods.title'))}</h1>
            <p class="dim">${esc(t('mods.intro', { folder: 'mods/' }))}</p>
          </div>
          <div class="mods-head-actions">
            <button type="button" class="btn primary" id="mods-install" ${busy ? 'disabled' : ''}>${icon('file-plus')}${esc(t('mods.install.button'))}</button>
            <button type="button" class="btn" id="mods-open-dir" ${busy ? 'disabled' : ''}>${icon('folder-open')}${esc(t('play.openModsFolder'))}</button>
            <button type="button" class="icon-btn" id="mods-refresh" aria-label="${esc(t('mods.refresh'))}" title="${esc(t('mods.refresh'))}" ${busy ? 'disabled' : ''}>${icon('refresh-cw', busy ? 'spin' : '')}</button>
          </div>
        </header>

        ${
          snap.rebuild_needed
            ? `<div class="banner warn" role="region" aria-label="${esc(t('mods.rebuildBannerLabel'))}">
                ${icon('triangle-alert')}
                <div class="banner-body">
                  <span>${esc(t('mods.rebuildBannerBody'))}</span>
                  <button type="button" class="btn primary sm" id="mods-go-rebuild">${icon('hammer')}${esc(t('mods.goToRebuild'))}</button>
                </div>
              </div>`
            : ''
        }

        ${
          total === 0
            ? `<section class="mods-empty">
                <span class="mods-empty-icon">${icon('package')}</span>
                <h2>${esc(t('mods.emptyTitle'))}</h2>
                <p>${esc(t('mods.emptyBody', { romfs: 'romfs/', exefs: 'exefs/' }))}</p>
                <div class="row wrap">
                  <button type="button" class="btn primary" id="mods-empty-install" ${busy ? 'disabled' : ''}>${icon('file-plus')}${esc(t('mods.install.button'))}</button>
                  <button type="button" class="btn" id="mods-empty-open" ${busy ? 'disabled' : ''}>${icon('folder-open')}${esc(t('play.openModsFolder'))}</button>
                </div>
              </section>`
            : `
              <section class="mods-toolbar">
                <div class="mods-toolbar-left">
                  <span class="mods-summary">${esc(summaryText)}</span>
                  <div class="mods-search">
                    ${icon('search')}
                    <input type="search" id="mods-search" value="${esc(query)}" aria-label="${esc(t('mods.filterLabel'))}" placeholder="${esc(t('mods.filterPlaceholder'))}">
                  </div>
                </div>
                <label class="switch">
                  <input type="checkbox" id="mods-dll-toggle" ${snap.dll_mods ? 'checked' : ''} ${busy ? 'disabled' : ''}>
                  <span class="switch-label">${esc(t('mods.allowDll'))}</span>
                </label>
              </section>

              <p class="mods-hint">${esc(t('mods.loadOrderHint'))}</p>

              ${
                visible.length === 0
                  ? `<div class="card"><p class="dim">${esc(t('mods.noFilterMatch'))}</p></div>`
                  : `<div class="mods-list" id="mods-list">
                      ${visible.map((m) => modCard(m, topOrder.indexOf(m.folder), topOrder.length, filtering)).join('')}
                    </div>`
              }
            `
        }
      </div>
      ${
        dropActive
          ? `<div class="mods-drop-overlay" aria-hidden="true">
              ${icon('file-plus')}
              <strong>${esc(t('mods.install.dropPrompt'))}</strong>
            </div>`
          : ''
      }
      ${installModalHtml()}
    `;

    refreshIcons();

    if (wasSearchFocused) {
      const input = el.querySelector('#mods-search');
      if (input) {
        input.focus();
        if (selStart !== null && selEnd !== null) input.setSelectionRange(selStart, selEnd);
      }
    } else if (wasInstNameIdx !== null) {
      const input = el.querySelector(`[data-inst-name="${wasInstNameIdx}"]`);
      if (input) {
        input.focus();
        if (selStart !== null && selEnd !== null) input.setSelectionRange(selStart, selEnd);
      }
    }

    wire();
  }

  async function runAction(fn, okToast) {
    if (busy) return;
    busy = true;
    draw();
    try {
      const next = await fn();
      if (next) snap = next;
      if (okToast) toast(okToast, 'ok');
    } catch (e) {
      toast(errText(e), 'error');
    } finally {
      busy = false;
      draw();
    }
  }

  async function moveFolder(folder, delta) {
    const order = topLevelFolders();
    const idx = order.indexOf(folder);
    const target = idx + delta;
    if (idx < 0 || target < 0 || target >= order.length) return;
    [order[idx], order[target]] = [order[target], order[idx]];
    await runAction(() => api('reorder_mods', { folders: order }));
  }

  async function moveFolderTo(sourceFolder, targetFolder) {
    if (!sourceFolder || !targetFolder || sourceFolder === targetFolder) return;
    const order = topLevelFolders();
    const from = order.indexOf(sourceFolder);
    const to = order.indexOf(targetFolder);
    if (from < 0 || to < 0) return;
    order.splice(from, 1);
    order.splice(to, 0, sourceFolder);
    await runAction(() => api('reorder_mods', { folders: order }));
  }

  function wire() {
    el.querySelector('#mods-install')?.addEventListener('click', (ev) => openInstallMenu(ev.currentTarget));
    el.querySelector('#mods-empty-install')?.addEventListener('click', (ev) => openInstallMenu(ev.currentTarget));

    el.querySelector('#mods-open-dir')?.addEventListener('click', () =>
      api('open_mods_dir').catch((e) => toast(errText(e), 'error')),
    );
    el.querySelector('#mods-empty-open')?.addEventListener('click', () =>
      api('open_mods_dir').catch((e) => toast(errText(e), 'error')),
    );
    el.querySelector('#mods-refresh')?.addEventListener('click', () => {
      confirmDelete = null;
      runAction(() => api('list_mods'));
    });
    el.querySelector('#mods-go-rebuild')?.addEventListener('click', () => ctx.go('play'));

    el.querySelector('#mods-search')?.addEventListener('input', (ev) => {
      query = ev.target.value;
      draw();
    });

    el.querySelector('#mods-dll-toggle')?.addEventListener('change', (ev) => {
      const enabled = ev.target.checked;
      runAction(async () => {
        await api('set_dll_mods', { enabled });
        snap.dll_mods = enabled;
        return api('list_mods');
      });
    });

    el.querySelectorAll('[data-toggle]').forEach((cb) => {
      cb.addEventListener('change', () => {
        const folder = cb.dataset.toggle;
        const enable = cb.checked;
        confirmDelete = null;
        runAction(() => api('toggle_mod', { folder, enable }));
      });
    });

    el.querySelectorAll('[data-move]').forEach((btn) => {
      btn.addEventListener('click', () => {
        confirmDelete = null;
        moveFolder(btn.dataset.folder, btn.dataset.move === 'up' ? -1 : 1);
      });
    });

    el.querySelectorAll('[data-open-folder]').forEach((btn) => {
      btn.addEventListener('click', () =>
        api('open_mod_dir', { folder: btn.dataset.openFolder }).catch((e) => toast(errText(e), 'error')),
      );
    });

    el.querySelectorAll('[data-ask-delete]').forEach((btn) => {
      btn.addEventListener('click', () => {
        confirmDelete = btn.dataset.askDelete;
        draw();
      });
    });

    el.querySelectorAll('[data-cancel-delete]').forEach((btn) => {
      btn.addEventListener('click', () => {
        confirmDelete = null;
        draw();
      });
    });

    el.querySelectorAll('[data-confirm-delete]').forEach((btn) => {
      btn.addEventListener('click', () => {
        const folder = btn.dataset.confirmDelete;
        confirmDelete = null;
        openDetails.delete(folder);
        runAction(() => api('delete_mod', { folder }), t('mods.deletedToast'));
      });
    });

    el.querySelectorAll('[data-details]').forEach((det) => {
      det.addEventListener('toggle', () => {
        if (det.open) openDetails.add(det.dataset.details);
        else openDetails.delete(det.dataset.details);
      });
    });

    // Install modal controls
    el.querySelector('#inst-cancel')?.addEventListener('click', () => closeInstallModal(true));
    el.querySelector('#inst-confirm')?.addEventListener('click', () => confirmInstall());
    el.querySelector('#install-backdrop')?.addEventListener('click', (ev) => {
      if (ev.target.id === 'install-backdrop' && !busy) closeInstallModal(true);
    });
    el.querySelectorAll('[data-inst-check]').forEach((cb) => {
      cb.addEventListener('change', () => {
        const idx = Number(cb.dataset.instCheck);
        if (installState?.items[idx]) {
          installState.items[idx].checked = cb.checked;
          draw();
        }
      });
    });
    el.querySelectorAll('[data-inst-name]').forEach((input) => {
      input.addEventListener('input', () => {
        const idx = Number(input.dataset.instName);
        if (installState?.items[idx]) {
          const prevMatch = existingFolderForStem(installState.items[idx].target_name);
          installState.items[idx].target_name = input.value;
          const nextMatch = existingFolderForStem(input.value);
          if (nextMatch !== prevMatch) {
            installState.items[idx].replace_existing = Boolean(nextMatch);
            draw();
          }
        }
      });
    });
    el.querySelectorAll('[data-inst-replace]').forEach((cb) => {
      cb.addEventListener('change', () => {
        const idx = Number(cb.dataset.instReplace);
        if (installState?.items[idx]) {
          installState.items[idx].replace_existing = cb.checked;
        }
      });
    });

    // Drag-and-drop reordering for top-level cards (only active when not filtering).
    el.querySelectorAll('.mod-card[draggable="true"]').forEach((card) => {
      card.addEventListener('dragstart', (ev) => {
        dragFolder = card.dataset.folder;
        card.classList.add('dragging');
        ev.dataTransfer.effectAllowed = 'move';
        ev.dataTransfer.setData('text/plain', dragFolder);
      });
      card.addEventListener('dragend', () => {
        dragFolder = null;
        el.querySelectorAll('.mod-card.dragging, .mod-card.drag-over').forEach((c) => c.classList.remove('dragging', 'drag-over'));
      });
      card.addEventListener('dragover', (ev) => {
        if (!dragFolder || dragFolder === card.dataset.folder) return;
        ev.preventDefault();
        ev.dataTransfer.dropEffect = 'move';
        card.classList.add('drag-over');
      });
      card.addEventListener('dragleave', () => card.classList.remove('drag-over'));
      card.addEventListener('drop', (ev) => {
        ev.preventDefault();
        card.classList.remove('drag-over');
        const src = dragFolder;
        const dst = card.dataset.folder;
        dragFolder = null;
        if (src && dst && src !== dst) moveFolderTo(src, dst);
      });
    });
  }

  ctx.onLanguage(draw);
  draw();
}
