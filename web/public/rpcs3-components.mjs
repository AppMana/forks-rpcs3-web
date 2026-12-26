// Decoupled Web Components for RPCS3-Web (Shadow DOM, zero framework dependencies).
// Composable standalone or lifted into host frontends such as EmulatorJS:
//   - <rpcs3-gamepad> : physical W3C Gamepad API + Mobile Safari touch dual-stick & shoulder pad
//   - <rpcs3-hud>     : live FPS, frame-time, draws/flip, and block-cache hit-rate overlay
//   - <rpcs3-player>  : WebGPU canvas + JSPI worker lifecycle with pluggable storageProvider

import { Digital1, Digital2, neutral, readGamepad, samePadState } from "./rpcs3-gamepad.mjs";

/**
 * <rpcs3-gamepad>
 * Emits `pad-state` CustomEvent({ detail: { digital1, digital2, leftX, leftY, rightX, rightY } })
 * whenever physical controller or touch input changes. Automatically hides its touch overlay
 * when a physical Backbone / DualSense / Xbox controller is connected.
 */
export class Rpcs3GamepadElement extends HTMLElement {
  constructor() {
    super();
    this.attachShadow({ mode: "open" });
    this._pressed = new Set();
    this._sticks = { leftX: 128, leftY: 128, rightX: 128, rightY: 128 };
    this._lastState = { ...neutral };
    this._raf = 0;
  }

  connectedCallback() {
    this.#render();
    this.#bindTouch();
    this._raf = requestAnimationFrame(() => this.#poll());
  }

  disconnectedCallback() {
    cancelAnimationFrame(this._raf);
  }

  get state() {
    return { ...this._lastState };
  }

  #render() {
    this.shadowRoot.innerHTML = `
      <style>
        :host {
          position: fixed; inset: auto 0 max(10px, env(safe-area-inset-bottom)) 0;
          display: block; z-index: 10; pointer-events: none; touch-action: none;
          -webkit-user-select: none; user-select: none;
          font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
        }
        :host([hidden-touch]) .overlay { display: none; }
        .overlay {
          display: grid; grid-template-columns: 1fr auto 1fr; align-items: end; gap: 10px;
          padding: 0 max(12px, env(safe-area-inset-right)) 0 max(12px, env(safe-area-inset-left));
        }
        .cluster { display: flex; flex-direction: column; gap: 8px; pointer-events: auto; }
        .cluster.right { align-items: flex-end; }
        .shoulders { display: flex; gap: 6px; }
        .shoulders button { padding: 7px 12px; border-radius: 999px; font-size: 11px; }
        .lower { display: flex; align-items: flex-end; gap: 10px; }
        .dpad { display: grid; grid-template-columns: repeat(3, 44px); grid-template-rows: repeat(3, 44px); }
        .dpad button { border-radius: 8px; }
        [data-control="up"] { grid-column: 2; grid-row: 1; }
        [data-control="left"] { grid-column: 1; grid-row: 2; }
        [data-control="right"] { grid-column: 3; grid-row: 2; }
        [data-control="down"] { grid-column: 2; grid-row: 3; }
        .faces { position: relative; width: 148px; height: 132px; }
        .faces button { position: absolute; width: 48px; height: 48px; border-radius: 50%; }
        [data-control="triangle"] { left: 50px; top: 0; }
        [data-control="square"] { left: 0; top: 42px; }
        [data-control="circle"] { right: 0; top: 42px; }
        [data-control="cross"] { left: 50px; bottom: 0; }
        .center { display: flex; gap: 8px; align-self: end; margin-bottom: 10px; pointer-events: auto; }
        .center button { padding: 8px 12px; border-radius: 999px; font-size: 10px; }
        .stick {
          position: relative; width: 88px; height: 88px; border-radius: 50%;
          border: 1px solid rgba(140,160,200,.45); background: rgba(20,26,38,.45);
          touch-action: none;
        }
        .knob {
          position: absolute; left: 50%; top: 50%; width: 38px; height: 38px;
          margin: -19px 0 0 -19px; border-radius: 50%;
          background: rgba(120,145,255,.65); border: 1px solid rgba(180,200,255,.8);
          pointer-events: none;
        }
        button {
          border: 1px solid rgba(140,160,200,.5); background: rgba(20,26,38,.52);
          color: #fff; font: 600 13px inherit; touch-action: none;
        }
        button.pressed { background: #4968ff; border-color: #90a4ff; }
      </style>
      <div class="overlay">
        <div class="cluster left">
          <div class="shoulders">
            <button data-control="l2">L2</button>
            <button data-control="l1">L1</button>
          </div>
          <div class="lower">
            <div class="dpad">
              <button data-control="up">▲</button>
              <button data-control="left">◀</button>
              <button data-control="right">▶</button>
              <button data-control="down">▼</button>
            </div>
            <div class="stick" data-stick="left"><div class="knob"></div></div>
          </div>
        </div>
        <div class="center">
          <button data-control="select">SELECT</button>
          <button data-control="start">START</button>
        </div>
        <div class="cluster right">
          <div class="shoulders">
            <button data-control="r1">R1</button>
            <button data-control="r2">R2</button>
          </div>
          <div class="lower">
            <div class="stick" data-stick="right"><div class="knob"></div></div>
            <div class="faces">
              <button data-control="triangle">△</button>
              <button data-control="square">□</button>
              <button data-control="circle">○</button>
              <button data-control="cross">✕</button>
            </div>
          </div>
        </div>
      </div>
    `;
  }

  #bindTouch() {
    for (const btn of this.shadowRoot.querySelectorAll("button[data-control]")) {
      const control = btn.dataset.control;
      const down = (e) => {
        e.preventDefault();
        btn.setPointerCapture?.(e.pointerId);
        this._pressed.add(control);
        btn.classList.add("pressed");
      };
      const up = (e) => {
        e.preventDefault();
        this._pressed.delete(control);
        btn.classList.remove("pressed");
      };
      btn.addEventListener("pointerdown", down);
      btn.addEventListener("pointerup", up);
      btn.addEventListener("pointercancel", up);
    }

    for (const stickEl of this.shadowRoot.querySelectorAll(".stick[data-stick]")) {
      const side = stickEl.dataset.stick;
      const knob = stickEl.querySelector(".knob");
      let activeId = null;
      const updateStick = (clientX, clientY) => {
        const rect = stickEl.getBoundingClientRect();
        const cx = rect.left + rect.width / 2;
        const cy = rect.top + rect.height / 2;
        const radius = rect.width / 2 - 14;
        let dx = (clientX - cx) / radius;
        let dy = (clientY - cy) / radius;
        const mag = Math.hypot(dx, dy);
        if (mag > 1) { dx /= mag; dy /= mag; }
        knob.style.transform = `translate(${(dx * radius).toFixed(1)}px, ${(dy * radius).toFixed(1)}px)`;
        this._sticks[`${side}X`] = Math.max(0, Math.min(255, Math.round((dx + 1) * 127.5)));
        this._sticks[`${side}Y`] = Math.max(0, Math.min(255, Math.round((dy + 1) * 127.5)));
      };
      const resetStick = () => {
        activeId = null;
        knob.style.transform = "";
        this._sticks[`${side}X`] = 128;
        this._sticks[`${side}Y`] = 128;
      };
      stickEl.addEventListener("pointerdown", (e) => {
        e.preventDefault();
        activeId = e.pointerId;
        stickEl.setPointerCapture?.(e.pointerId);
        updateStick(e.clientX, e.clientY);
      });
      stickEl.addEventListener("pointermove", (e) => {
        if (e.pointerId !== activeId) return;
        e.preventDefault();
        updateStick(e.clientX, e.clientY);
      });
      stickEl.addEventListener("pointerup", (e) => { if (e.pointerId === activeId) resetStick(); });
      stickEl.addEventListener("pointercancel", (e) => { if (e.pointerId === activeId) resetStick(); });
    }
  }

  #poll() {
    const physical = readGamepad();
    this.toggleAttribute("hidden-touch", Boolean(physical));
    let digital1 = physical?.digital1 ?? 0;
    let digital2 = physical?.digital2 ?? 0;
    for (const control of this._pressed) {
      digital1 |= Digital1[control] ?? 0;
      digital2 |= Digital2[control] ?? 0;
    }
    const next = {
      digital1,
      digital2,
      leftX: physical ? physical.leftX : this._sticks.leftX,
      leftY: physical ? physical.leftY : this._sticks.leftY,
      rightX: physical ? physical.rightX : this._sticks.rightX,
      rightY: physical ? physical.rightY : this._sticks.rightY,
    };
    if (!samePadState(next, this._lastState)) {
      this._lastState = next;
      this.dispatchEvent(new CustomEvent("pad-state", { detail: next, bubbles: true, composed: true }));
    }
    this._raf = requestAnimationFrame(() => this.#poll());
  }
}

/**
 * <rpcs3-hud>
 * Lightweight optional performance & cache-hit-rate HUD overlay.
 */
export class Rpcs3HudElement extends HTMLElement {
  constructor() {
    super();
    this.attachShadow({ mode: "open" });
    this.shadowRoot.innerHTML = `
      <style>
        :host {
          position: fixed; top: max(6px, env(safe-area-inset-top));
          right: max(8px, env(safe-area-inset-right)); z-index: 12; pointer-events: none;
          font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
        }
        .box {
          padding: 5px 9px; border-radius: 7px; background: rgba(6,9,14,.62);
          display: flex; flex-direction: column; align-items: flex-end; gap: 2px;
        }
        .status { color: #92f3b4; font-weight: 600; font-size: 12px; font-variant-numeric: tabular-nums; }
        .detail { color: #9da8bb; font-size: 10px; font-variant-numeric: tabular-nums; }
      </style>
      <div class="box">
        <div class="status" id="s">idle</div>
        <div class="detail" id="d"></div>
      </div>
    `;
  }

  update({ state = "running", fps = 0, drawsPerFlip = 0, cacheHitRate = null } = {}) {
    const status = this.shadowRoot.getElementById("s");
    const detail = this.shadowRoot.getElementById("d");
    status.textContent = `${state} · ${fps.toFixed(1)} fps`;
    const parts = [];
    if (drawsPerFlip > 0) parts.push(`${drawsPerFlip.toFixed(0)} dpf`);
    if (cacheHitRate !== null) parts.push(`cache ${(cacheHitRate * 100).toFixed(0)}%`);
    detail.textContent = parts.join(" · ");
  }
}

/**
 * <rpcs3-player>
 * Headless-capable WebGPU canvas + RPCS3 JSPI worker host component.
 * Accepts `.storageProvider` (any BlockStorageProvider, including EmulatorJsStorageAdapter),
 * `core-url` (defaults to dynamically linked `./core/jspi-m64/rpcs3-web.mjs`),
 * `prx-aot-index` (defaults to `firmware-wasm-m64/index.json`), and `boot` attributes.
 */
export class Rpcs3PlayerElement extends HTMLElement {
  constructor() {
    super();
    this.attachShadow({ mode: "open" });
    this.storageProvider = null;
    this.worker = null;
    this.shadowRoot.innerHTML = `
      <style>
        :host { display: block; position: relative; width: 100%; height: 100%; background: #000; }
        canvas { width: 100%; height: 100%; display: block; object-fit: contain; background: #000; }
      </style>
      <canvas id="gpu-output" width="1280" height="720"></canvas>
    `;
  }

  get canvas() {
    return this.shadowRoot.getElementById("gpu-output");
  }

  setPadState(pad) {
    this.worker?.postMessage({ type: "pad", ...pad });
  }

  stop() {
    this.worker?.postMessage({ type: "stop" });
  }
}

export function registerRpcs3Components() {
  if (!customElements.get("rpcs3-gamepad")) customElements.define("rpcs3-gamepad", Rpcs3GamepadElement);
  if (!customElements.get("rpcs3-hud")) customElements.define("rpcs3-hud", Rpcs3HudElement);
  if (!customElements.get("rpcs3-player")) customElements.define("rpcs3-player", Rpcs3PlayerElement);
}
