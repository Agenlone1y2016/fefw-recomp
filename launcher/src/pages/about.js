import { getVersion } from '@tauri-apps/api/app';
import { Marked } from 'marked';
import DOMPurify from 'dompurify';
import { api, esc, icon, refreshIcons, toast, errText } from '../util.js';
import { upd, checkNow, available, downgradeAvailable } from '../update.js';
import { t } from '../i18n.js';
import { updText } from '../rusttext.js';

const mib = (b) => (b / (1024 * 1024)).toFixed(0);

/* The update progress lines and the end-of-update sentence come from update.rs in English; rusttext.js translates them. */
const updMessage = (m) => (m ? updText({ message: m }) : '');

const notesMarkdown = new Marked({
  gfm: true,
  breaks: false,
  renderer: {
    // Keep links and images as plain text so remote notes cannot navigate the webview or fetch external resources.
    link({ tokens }) {
      return this.parser.parseInline(tokens);
    },
    image({ text }) {
      return esc(text || '');
    },
    checkbox({ checked }) {
      return checked ? '[x] ' : '[ ] ';
    },
    html() {
      return '';
    },
  },
});

const NOTES_PURIFY_OPTS = {
  ALLOWED_TAGS: [
    'h1', 'h2', 'h3', 'h4', 'h5', 'h6',
    'p', 'br', 'hr',
    'ul', 'ol', 'li',
    'blockquote',
    'pre', 'code',
    'strong', 'em', 'del', 's',
    'table', 'thead', 'tbody', 'tr', 'th', 'td',
  ],
  ALLOWED_ATTR: ['align', 'start'],
};

/** The release notes from their "Changes" part on (the install steps above it are for new players), as sanitized GFM HTML. */
export function notesHtml(md) {
  const lines = String(md || '').split('\n');
  const from = lines.findIndex((l) => /^(#+\s*)?(\*\*)?(changes|what's new|new)\b/i.test(l.trim()));
  const slice = lines.slice(from >= 0 ? from : 0).join('\n');
  const rendered = notesMarkdown.parse(slice);
  return DOMPurify.sanitize(typeof rendered === 'string' ? rendered : '', NOTES_PURIFY_OPTS);
}

function updateCard(cfg) {
  const c = upd.check;
  const s = upd.status;
  const running = s.state === 'running';
  let body;
  if (c && !c.package) {
    body = `<p class="dim">${esc(t('about.checkout'))}</p>`;
  } else if (s.state === 'done') {
    // The pack text is plain, and the emphasis is markup added here, so a pack can never inject markup.
    const reason = s.rebuild_reason ? ` (${s.rebuild_reason})` : '';
    const rebuild =
      s.rebuild === true
        ? `<div class="banner warn">${icon('hammer')}<div><strong>${esc(t('about.rebuildNeeded'))}</strong>${esc(
            t('about.rebuildNeededRest').replace('{reason}', reason),
          )}</div></div>`
        : s.rebuild === false
          ? `<div class="banner ok">${icon('circle-check')}<div>${esc(t('about.rebuildNotNeeded'))}</div></div>`
          : '';
    const warning = s.warning ? `<div class="banner warn">${icon('triangle-alert')}<div>${esc(s.warning)}</div></div>` : '';
    body = `<div class="banner ok">${icon('circle-check')}<div>${esc(updMessage(s.message))}</div></div>${warning}${rebuild}
      <div class="row"><button class="btn primary" id="restart">${icon('rotate-cw')}${esc(t('about.restartLauncher'))}</button></div>`;
  } else if (running) {
    const pct = s.total ? Math.floor((100 * s.done) / s.total) : null;
    body = `<p class="dim">${esc(updMessage(s.message))}</p><progress max="100" ${pct === null ? '' : `value="${pct}"`}></progress>
      <div class="row"><button class="btn quiet" id="cancel" ${s.phase === 'download' ? '' : 'disabled'}>${esc(t('common.cancel'))}</button></div>`;
  } else if (available() || downgradeAvailable()) {
    const r = c.latest;
    const isDowngrade = downgradeAvailable();
    const badge = r.prerelease
      ? ` <span class="chip warn">${icon('sparkles')}${esc(t('about.prereleaseBadge'))}</span>`
      : '';
    const heading = isDowngrade
      ? esc(t('about.returnToStable', { version: r.version }))
      : esc(t('about.available', { version: r.version }));
    const btnIcon = isDowngrade ? icon('undo-2') : icon('download');
    const btnLabel = isDowngrade
      ? esc(t('about.returnToStableBtn', { version: r.version }))
      : esc(t('about.updateTo', { version: r.version }));
    body = `<p><strong>${heading}</strong>${badge} <span class="faint">${esc(t('about.availableMeta', { current: c.current, size: mib(r.size) }))}</span></p>
      ${r.notes ? `<div class="notes">${notesHtml(r.notes)}</div>` : ''}
      ${r.page ? `<p class="faint">${esc(t('about.fullNotes'))}${/^https:\/\//i.test(r.page.trim())
        ? `<a href="#" class="notes-link" id="release-page-link" data-url="${esc(r.page.trim())}">${esc(r.page.trim())}</a>`
        : esc(r.page)}</p>` : ''}
      ${s.state === 'error' ? `<div class="banner danger">${icon('circle-x')}<div>${esc(updMessage(s.message))}</div></div>` : ''}
      ${r.asset_url
        ? `<p class="faint">${esc(t('about.downloadHint'))}</p>
      <div class="row"><button class="btn primary" id="update" ${upd.checking ? 'disabled' : ''}>${btnIcon}${btnLabel}</button></div>`
        : `<div class="banner info">${icon('info')}<div>${esc(t('about.noPackage'))}</div></div>`}`;
  } else {
    const line = upd.checking
      ? `${icon('loader-circle', 'spin')} ${esc(t('about.checking'))}`
      : upd.error
        ? `<span class="chip danger">${icon('circle-alert')}${esc(upd.error)}</span>`
        : c
          ? esc(t('about.latest', { version: c.current }))
          : esc(t('about.notChecked'));
    body = `<p class="dim">${line}</p>`;
  }
  return `
    <div class="card" id="updates">
      <h2>${icon('circle-arrow-up')}${esc(t('about.updates'))}</h2>
      <div class="stack">${body}</div>
      <div class="row wrap update-foot">
        <button class="btn" id="check" ${upd.checking || running ? 'disabled' : ''}>${icon('refresh-cw')}${esc(t('about.checkNow'))}</button>
        <label class="switch"><input type="checkbox" id="auto" ${cfg.skip_update_check ? '' : 'checked'}> ${esc(t('about.checkOnStart'))}</label>
        <label class="switch"><input type="checkbox" id="prerelease" ${cfg.prerelease_channel ? 'checked' : ''} ${running ? 'disabled' : ''}> ${esc(t('about.prereleaseChannel'))}</label>
      </div>
      <p class="faint">${esc(t('about.prereleaseHint'))}</p>
    </div>`;
}

export async function render(el, ctx) {
  let version = '';
  try {
    version = await getVersion();
  } catch {
    version = 'dev';
  }
  let cfg = await api('get_config');
  upd.status = await api('update_status');

  function draw() {
    el.innerHTML = `
    <div class="page">
      <div class="hero">
        <h1>${esc(t('about.title'))}</h1>
        <p class="dim">${esc(t('about.intro'))}</p>
      </div>
      ${updateCard(cfg)}
      <div class="card">
        <h2>${icon('info')}${esc(t('brand.name'))} ${esc(t('about.launcherWord'))}</h2>

        <dl class="kv">
          <dt>${esc(t('about.version'))}</dt><dd>${esc(version)}</dd>
          <dt>${esc(t('about.licence'))}</dt><dd>GPL-3.0-or-later</dd>
          <dt>${esc(t('about.builtWith'))}</dt><dd>Tauri 2, Lucide icons (ISC)</dd>
          <dt>${esc(t('about.credits'))}</dt><dd>${esc(t('about.creditsText'))}</dd>
        </dl>
      </div>
      <div class="banner warn">
        ${icon('triangle-alert')}
        <div>${esc(t('about.legal'))}</div>
      </div>
    </div>`;
    refreshIcons();
    el.querySelector('#check')?.addEventListener('click', () => checkNow());
    el.querySelector('#auto')?.addEventListener('change', async (ev) => {
      const saved = cfg;
      cfg = { ...cfg, skip_update_check: !ev.target.checked };
      await api('save_config', { config: cfg }).catch((e) => {
        cfg = saved;
        draw(); // the box shows what is saved
        toast(errText(e), 'error');
      });
    });
    el.querySelector('#prerelease')?.addEventListener('change', async (ev) => {
      const saved = cfg;
      cfg = { ...cfg, prerelease_channel: ev.target.checked };
      try {
        await api('save_config', { config: cfg });
        checkNow({ clear: true });
      } catch (e) {
        cfg = saved;
        draw();
        toast(errText(e), 'error');
      }
    });
    el.querySelector('#update')?.addEventListener('click', () =>
      api('start_update', { release: upd.check.latest }).catch((e) => toast(errText(e), 'error')),
    );
    el.querySelector('#cancel')?.addEventListener('click', () => api('cancel_update'));
    el.querySelector('#restart')?.addEventListener('click', () => api('restart_launcher').catch((e) => toast(errText(e), 'error')));
    el.querySelector('#release-page-link')?.addEventListener('click', (ev) => {
      ev.preventDefault();
      const url = ev.currentTarget.dataset.url;
      if (url) api('open_external_url', { url }).catch((e) => toast(errText(e), 'error'));
    });
  }

  // redraw on update events while this page is shown
  const listener = () => {
    if (!el.querySelector('#updates')) {
      upd.listeners.delete(listener);
      return;
    }
    const prog = el.querySelector('#updates progress');
    const s = upd.status;
    if (prog && s.state === 'running' && s.phase === 'download' && s.total) {
      prog.value = Math.floor((100 * s.done) / s.total); // no full redraw for every download tick
      prog.previousElementSibling.textContent = updMessage(s.message);
      return;
    }
    draw();
  };
  upd.listeners.add(listener);
  ctx.onLanguage(draw);
  draw();
}
