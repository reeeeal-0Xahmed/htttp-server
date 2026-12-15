/* ------------------------------------------------------------------ */
/* htttp server — frontend behaviour                                   */
/*                                                                     */
/* Plain DOM APIs, no dependencies. The inspector performs real         */
/* same-origin fetch() requests against the C server that delivered     */
/* this page, and reports only what the browser can observe.            */
/* ------------------------------------------------------------------ */

(() => {
  'use strict';

  const $ = (selector, root = document) => root.querySelector(selector);
  const $$ = (selector, root = document) => Array.from(root.querySelectorAll(selector));

  const form = $('#inspector-form');
  const input = $('#request-path');
  const replay = $('#replay');
  const logList = $('#request-log');
  const logEmpty = $('#log-empty');
  const motionToggle = $('#motion-toggle');

  const resBadge = $('#res-badge');
  const resStatus = $('#res-status');
  const resRtt = $('#res-rtt');
  const resType = $('#res-type');
  const resSize = $('#res-size');
  const resUrl = $('#res-url');
  const resNote = $('#res-note');
  const inspectorError = $('#inspector-error');

  const reducedMotion = window.matchMedia('(prefers-reduced-motion: reduce)');
  const MOTION_KEY = 'htttp-motion-off';
  const MAX_LOG = 6;
  const FETCH_TIMEOUT_MS = 10000;

  const state = {
    busy: false,
    lastPath: null,
    motionOff: false,
  };

  /* ------------------------------------------------------------------ */
  /* Motion preference                                                   */
  /* ------------------------------------------------------------------ */

  function setMotion(off) {
    state.motionOff = off;
    document.documentElement.classList.toggle('motion-off', off);
    if (motionToggle) {
      motionToggle.textContent = off ? 'Animations: off' : 'Animations: on';
      motionToggle.setAttribute('aria-pressed', String(off));
    }
  }

  function initMotion() {
    const stored = window.localStorage.getItem(MOTION_KEY);
    setMotion(stored === null ? reducedMotion.matches : stored === '1');

    if (motionToggle) {
      motionToggle.addEventListener('click', () => {
        setMotion(!state.motionOff);
        window.localStorage.setItem(MOTION_KEY, state.motionOff ? '1' : '0');
      });
    }

    // Follow the OS setting only while the user has not chosen explicitly.
    reducedMotion.addEventListener('change', (event) => {
      if (window.localStorage.getItem(MOTION_KEY) === null) {
        setMotion(event.matches);
      }
    });
  }

  /* ------------------------------------------------------------------ */
  /* Pipeline indicator (conceptual, driven locally — not telemetry)     */
  /* ------------------------------------------------------------------ */

  const STAGES = ['client', 'tls', 'queue', 'worker', 'files', 'response'];
  const nodes = new Map(
    STAGES.map((stage) => [stage, document.querySelector(`[data-stage="${stage}"]`)])
  );
  let pipeToken = 0;

  const sleep = (ms) => new Promise((resolve) => window.setTimeout(resolve, ms));

  function resetPipeline() {
    nodes.forEach((node) => node && node.classList.remove('is-active', 'is-done'));
    $$('[data-link]').forEach((link) => link.classList.remove('is-active'));
  }

  async function animatePipeline() {
    const token = ++pipeToken;
    resetPipeline();

    const ordered = STAGES.map((stage) => nodes.get(stage)).filter(Boolean);

    if (state.motionOff) {
      ordered.forEach((node) => node.classList.add('is-done'));
      return;
    }

    for (const node of ordered) {
      if (token !== pipeToken) return;
      node.classList.add('is-active');
      const link = document.querySelector(`[data-link="${node.dataset.stage}"]`);
      if (link) link.classList.add('is-active');

      await sleep(260);
      if (token !== pipeToken) return;
      node.classList.remove('is-active');
      node.classList.add('is-done');
      if (link) link.classList.remove('is-active');
    }
  }

  /* ------------------------------------------------------------------ */
  /* Helpers                                                             */
  /* ------------------------------------------------------------------ */

  /** Resolve user input to a same-origin path, or null if it is not one. */
  function toSameOriginPath(raw) {
    const value = String(raw || '').trim();
    if (!value) return null;

    let url;
    try {
      url = new URL(value, window.location.origin);
    } catch {
      return null;
    }

    if (url.origin !== window.location.origin) return null;
    if (url.protocol !== window.location.protocol) return null;

    return url.pathname + url.search;
  }

  function formatBytes(bytes) {
    if (!Number.isFinite(bytes) || bytes < 0) return '—';
    if (bytes < 1024) return `${bytes} B`;
    return `${(bytes / 1024).toFixed(1)} kB`;
  }

  function describeError(err) {
    if (err && err.name === 'AbortError') return 'Request timed out after 10 s.';
    if (err instanceof TypeError) {
      return 'Network error — is the C server running and trusted by this browser?';
    }
    return err && err.message ? err.message : 'Unknown request error.';
  }

  function setBadge(text, tone) {
    if (!resBadge) return;
    const tones = {
      good: 'chip chip-accent',
      warn: 'chip border-warn/40 bg-warn/10 text-warn',
      bad: 'chip border-bad/40 bg-bad/10 text-bad',
      idle: 'chip',
    };
    resBadge.className = tones[tone] || tones.idle;
    resBadge.textContent = text;
  }

  function showPending(path) {
    setBadge('sending', 'idle');
    if (resStatus) {
      resStatus.textContent = '…';
      resStatus.className = 'result-val text-slate-400';
    }
    if (resRtt) resRtt.textContent = '—';
    if (resType) resType.textContent = '—';
    if (resSize) resSize.textContent = '—';
    if (resUrl) resUrl.textContent = path;
    if (inspectorError) {
      inspectorError.hidden = true;
      inspectorError.textContent = '';
    }
    if (resNote) resNote.textContent = 'Waiting for the server to answer…';
  }

  function showError(message, path, elapsedMs) {
    setBadge('error', 'bad');
    if (resStatus) {
      resStatus.textContent = 'no response';
      resStatus.className = 'result-val text-bad';
    }
    if (resRtt) resRtt.textContent = Number.isFinite(elapsedMs) ? `${elapsedMs.toFixed(1)} ms` : '—';
    if (resType) resType.textContent = '—';
    if (resSize) resSize.textContent = '—';
    if (resUrl) resUrl.textContent = path || '—';
    if (inspectorError) {
      inspectorError.hidden = false;
      inspectorError.textContent = message;
    }
    if (resNote) {
      resNote.textContent = 'The browser could not complete the request. A self-signed certificate must be trusted before fetch() can succeed.';
    }
    pushLog({ label: 'ERR', path: path || '—', ms: elapsedMs, tone: 'bad' });
  }

  function showResult(response, path, elapsedMs, bodyBytes) {
    const ok = response.status >= 200 && response.status < 300;
    const redirect = response.status >= 300 && response.status < 400;
    const clientError = response.status >= 400 && response.status < 500;

    const tone = ok ? 'good' : redirect ? 'warn' : clientError ? 'warn' : 'bad';
    setBadge(`${response.status}`, tone);

    if (resStatus) {
      resStatus.textContent = `${response.status} ${response.statusText || ''}`.trim();
      resStatus.className = `result-val ${ok ? 'text-good' : 'text-warn'}`;
    }
    if (resRtt) {
      resRtt.textContent = `${elapsedMs.toFixed(1)} ms`;
      resRtt.className = 'result-val text-slate-100';
    }

    const contentType = response.headers.get('content-type');
    if (resType) {
      resType.textContent = contentType || 'not sent';
      resType.className = `result-val ${contentType ? 'text-slate-100' : 'text-slate-500'}`;
    }

    const contentLength = Number.parseInt(response.headers.get('content-length') || '', 10);
    const measured = Number.isFinite(contentLength) && contentLength >= 0 ? contentLength : bodyBytes;
    if (resSize) resSize.textContent = formatBytes(measured);

    if (resUrl) resUrl.textContent = response.url || path;

    if (resNote) {
      resNote.textContent = ok
        ? 'The server returned a 200-class response. Body bytes are measured in the browser after headers arrive.'
        : `This is a real ${response.status} produced by the server; the browser did not invent it.`;
    }

    pushLog({
      label: String(response.status),
      path,
      ms: elapsedMs,
      tone: ok ? 'good' : clientError ? 'warn' : 'bad',
    });
  }

  /* ------------------------------------------------------------------ */
  /* Request log                                                         */
  /* ------------------------------------------------------------------ */

  function pushLog(entry) {
    if (!logList) return;
    if (logEmpty && logEmpty.isConnected) logEmpty.remove();

    const row = document.createElement('li');
    row.className = 'log-row';

    const status = document.createElement('span');
    status.className = 'log-status ' + (entry.tone === 'good' ? 'log-ok' : entry.tone === 'warn' ? 'log-client' : 'log-bad');
    status.textContent = entry.label;

    const path = document.createElement('span');
    path.className = 'truncate text-slate-400';
    path.textContent = entry.path;
    path.title = entry.path;

    const time = document.createElement('span');
    time.className = 'text-right text-slate-500';
    time.textContent = Number.isFinite(entry.ms) ? `${entry.ms.toFixed(1)} ms` : '—';

    row.append(status, path, time);
    logList.prepend(row);

    while (logList.children.length > MAX_LOG) {
      logList.lastElementChild.remove();
    }
  }

  /* ------------------------------------------------------------------ */
  /* Inspector request                                                   */
  /* ------------------------------------------------------------------ */

  async function runRequest(pathInput) {
    if (state.busy) return;

    const path = toSameOriginPath(pathInput);
    if (!path) {
      showError('Enter a path such as /about, or a same-origin URL. Other origins are not requested.', pathInput, NaN);
      return;
    }

    state.busy = true;
    state.lastPath = path;
    if (replay) replay.disabled = true;
    const submit = form ? form.querySelector('button[type="submit"]') : null;
    if (submit) submit.disabled = true;

    showPending(path);
    animatePipeline();

    const started = performance.now();
    const controller = new AbortController();
    const timer = window.setTimeout(() => controller.abort(), FETCH_TIMEOUT_MS);
    let response = null;
    let failure = null;
    let elapsed = 0;

    try {
      response = await fetch(path, {
        method: 'GET',
        cache: 'no-store',
        redirect: 'follow',
        signal: controller.signal,
        headers: { Accept: '*/*' },
      });
      elapsed = performance.now() - started; // headers received
    } catch (err) {
      failure = err;
      elapsed = performance.now() - started;
    } finally {
      window.clearTimeout(timer);
    }

    let bodyBytes = NaN;
    if (response) {
      try {
        const text = await response.text();
        bodyBytes = new TextEncoder().encode(text).length;
      } catch {
        bodyBytes = NaN;
      }
      showResult(response, path, elapsed, bodyBytes);
    } else {
      showError(describeError(failure), path, elapsed);
    }

    state.busy = false;
    if (replay) replay.disabled = false;
    if (submit) submit.disabled = false;
  }

  /* ------------------------------------------------------------------ */
  /* Wiring                                                              */
  /* ------------------------------------------------------------------ */

  function initInspector() {
    if (!form || !input) return;

    form.addEventListener('submit', (event) => {
      event.preventDefault();
      runRequest(input.value);
    });

    $$('#presets [data-path]').forEach((button) => {
      button.addEventListener('click', () => {
        const path = button.dataset.path;
        if (!path) return;
        input.value = path;
        runRequest(path);
      });
    });

    if (replay) {
      replay.addEventListener('click', () => {
        if (state.lastPath) runRequest(state.lastPath);
      });
    }

    // Keep the visible field honest if the user pastes an absolute URL.
    input.addEventListener('blur', () => {
      const normalized = toSameOriginPath(input.value);
      if (normalized) input.value = normalized;
    });
  }

  function init() {
    initMotion();
    initInspector();
    resetPipeline();
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', init, { once: true });
  } else {
    init();
  }
})();
