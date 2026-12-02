/**
 * Liner Desktop -> ShaderOverlay 3D Spatial Lyrics WebSocket Bridge
 *
 * Streams exact word-by-word OverlayStatePayload + high-precision audio clock
 * from tryliner/desktop (Electron/React) to ShaderOverlay's built-in RFC 6455
 * WebSocket server (default: ws://127.0.0.1:24891).
 *
 * Usage options:
 *   1. Paste into Liner's DevTools console (Ctrl+Shift+I in Liner), OR
 *   2. Require/import from a custom preload / userscript in your Liner fork, OR
 *   3. Skip this script altogether and launch Liner with:
 *        liner.exe --remote-debugging-port=9222
 *      so ShaderOverlay attaches automatically via Chrome DevTools Protocol (CDP).
 */
(() => {
  if (window.__shaderOverlayBridgeInstalled) return;
  window.__shaderOverlayBridgeInstalled = true;

  const WS_URL = window.__SHADER_OVERLAY_WS || "ws://127.0.0.1:24891";
  let ws = null;
  let lastState = null;
  let lastSentKey = "";
  let reconnectTimer = null;

  function liveClock(st) {
    const now = Date.now();
    const audio = window.__liner_audio;
    let positionMs = st ? (st.positionMs || 0) : 0;
    let playing = st ? st.status === "playing" : false;
    let playbackRate = st && st.playbackRate > 0 ? st.playbackRate : 1;

    if (audio && Number.isFinite(audio.currentTime)) {
      positionMs = Math.round(audio.currentTime * 1000);
      playing = !audio.paused && !audio.ended;
      if (audio.playbackRate > 0) playbackRate = audio.playbackRate;
    } else if (st && playing && st.positionAt) {
      positionMs = Math.max(0, positionMs + Math.round((now - st.positionAt) * playbackRate));
    }
    return { positionMs, positionAt: now, playing, playbackRate };
  }

  function pushFull(st) {
    if (!st || !ws || ws.readyState !== WebSocket.OPEN) return;
    const clk = liveClock(st);
    const trackKey =
      ((st.lyrics && st.lyrics.trackId) || (st.track && st.track.id) || "") +
      ":" +
      (st.lyrics && st.lyrics.lines ? st.lyrics.lines.length : 0);
    lastSentKey = trackKey;
    ws.send(
      JSON.stringify({
        status: clk.playing ? "playing" : "paused",
        track: st.track || null,
        positionMs: clk.positionMs,
        positionAt: clk.positionAt,
        playbackRate: clk.playbackRate,
        durationMs: st.durationMs || 0,
        lyrics: st.lyrics || null,
      })
    );
  }

  function pushTick() {
    if (!lastState || !ws || ws.readyState !== WebSocket.OPEN) return;
    const clk = liveClock(lastState);
    const key =
      ((lastState.lyrics && lastState.lyrics.trackId) ||
        (lastState.track && lastState.track.id) ||
        "") +
      ":" +
      (lastState.lyrics && lastState.lyrics.lines ? lastState.lyrics.lines.length : 0);
    if (key !== lastSentKey) {
      pushFull(lastState);
      return;
    }
    ws.send(
      JSON.stringify({
        tick: true,
        status: clk.playing ? "playing" : "paused",
        positionMs: clk.positionMs,
        positionAt: clk.positionAt,
        playbackRate: clk.playbackRate,
      })
    );
  }

  function onNewState(st) {
    if (!st) return;
    lastState = st;
    pushFull(st);
  }

  function hookLinerElectron() {
    const api = window.linerElectron;
    if (!api) return;

    // Overlay renderer window path
    if (typeof api.getOverlayInitialState === "function") {
      Promise.resolve(api.getOverlayInitialState())
        .then(onNewState)
        .catch(() => {});
    }
    if (typeof api.onOverlayState === "function") {
      try {
        api.onOverlayState(onNewState);
      } catch {}
    }

    // Main renderer window path (intercepts useOverlaySync -> overlayUpdateState)
    if (typeof api.overlayUpdateState === "function" && !api.__soBridgeWrapped) {
      const orig = api.overlayUpdateState.bind(api);
      api.overlayUpdateState = (payload) => {
        onNewState(payload);
        return orig(payload);
      };
      api.__soBridgeWrapped = true;
    }
  }

  function connect() {
    clearTimeout(reconnectTimer);
    try {
      ws = new WebSocket(WS_URL);
      ws.onopen = () => {
        if (lastState) pushFull(lastState);
      };
      ws.onclose = () => {
        ws = null;
        reconnectTimer = setTimeout(connect, 2000);
      };
      ws.onerror = () => {
        try { ws.close(); } catch {}
      };
    } catch {
      reconnectTimer = setTimeout(connect, 2000);
    }
  }

  hookLinerElectron();
  connect();
  setInterval(pushTick, 150);
  console.info("[ShaderOverlay] Liner WebSocket bridge active ->", WS_URL);
})();
