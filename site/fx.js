// ShadeTube site: motion. No dependencies. Everything stands still with "reduce motion", and the hero's canvas sleeps
// while it is off screen or the tab is hidden.
//   - the hero's sound floor: a spectrogram of a made-up song flying toward you, the app floating above it
//   - the stage that settles as you scroll, the phones that open like a fan, the tour's sticky screen
//   - headings that rise word by word, a statement lit word by word as you scroll (like the app's lyrics)
//   - counters, labels that decode, light that follows the pointer, tilting cards, magnetic buttons, a ticker that
//     runs faster while you scroll, a gallery bent like a wide screen, a footer wordmark that answers the pointer
(function () {
  "use strict";
  var doc = document, root = doc.documentElement, win = window;
  var still = win.matchMedia && win.matchMedia("(prefers-reduced-motion: reduce)").matches;
  var finePointer = win.matchMedia && win.matchMedia("(hover: hover) and (pointer: fine)").matches;
  var wide = win.matchMedia ? win.matchMedia("(min-width: 1001px)") : { matches: true };
  var clamp = function (v, a, b) { return Math.max(a, Math.min(b, v)); };
  var lerp = function (a, b, t) { return a + (b - a) * t; };
  var smooth = function (t) { t = clamp(t, 0, 1); return t * t * (3 - 2 * t); };
  var easeOut = function (t) { t = clamp(t, 0, 1); return 1 - Math.pow(1 - t, 3); };
  var $$ = function (sel, el) { return Array.prototype.slice.call((el || doc).querySelectorAll(sel)); };
  var onScreen = function (r, vh, m) { m = m || 0; return r.bottom > -m && r.top < vh + m; };

  // ---- the accent, as the canvas needs it (rgb), refreshed now and then (a swatch changes it) ----
  var accent = [221, 255, 71];
  function readAccent() {
    var probe = readAccent.el || (readAccent.el = doc.createElement("i"));
    if (!probe.parentNode) { probe.style.cssText = "position:absolute;width:0;height:0;color:var(--accent)"; doc.body.appendChild(probe); }
    var m = /(\d+)[,\s]+(\d+)[,\s]+(\d+)/.exec(getComputedStyle(probe).color);
    if (m) accent = [+m[1], +m[2], +m[3]];
  }
  readAccent();

  // ---- reading progress: a thin accent line under the nav ----
  var nav = doc.getElementById("nav"), bar = null;
  if (nav) {
    bar = doc.createElement("div");
    bar.className = "progress";
    bar.setAttribute("aria-hidden", "true");
    bar.innerHTML = "<i></i>";
    nav.appendChild(bar);
  }

  // ---- pointer, shared ----
  var ptr = { x: -1e4, y: -1e4, sx: -1e4, sy: -1e4, seen: false };
  if (finePointer) doc.addEventListener("pointermove", function (e) { ptr.x = e.clientX; ptr.y = e.clientY; ptr.seen = true; }, { passive: true });

  // =================================================================================================================
  // The hero's sound floor. Each ridge is the spectrum of one moment of a song that exists only here (a kick on every
  // beat at 118 BPM, a snare on two and four, hi-hats, a chord that changes every bar), bass in the middle, treble at
  // the edges. The newest moment appears at the horizon and the ridges travel toward you; the pointer turns the music
  // up where it is, scrolling makes it run faster.
  // =================================================================================================================
  var hero = doc.querySelector(".hero"), canvas = doc.querySelector(".waves");
  var ctx = canvas && canvas.getContext && canvas.getContext("2d");
  var W = 0, H = 0, dpr = 1, horizon = 0, floorY = 0, cx = 0, SPAN = 0, heroVisible = true;
  var ROWS = 40, BINS = 96, DZ = 0.2, rows = [], phase = 0, songT = 0;
  var BEAT = 60 / 118, RPS = 7.5;
  var BG = "rgb(15,13,11)";
  var heroPtr = { x: 0.5, tx: 0.5, k: 0, tk: 0 };

  function hash(n) { var x = Math.sin(n * 127.1 + 311.7) * 43758.5453; return x - Math.floor(x); }
  function vnoise(x) { var i = Math.floor(x), f = x - i; f = f * f * (3 - 2 * f); return lerp(hash(i), hash(i + 1), f); }
  function gauss(x, c, w) { var d = (x - c) / w; return Math.exp(-d * d); }

  function spectrum(tau) {
    var out = new Float32Array(BINS);
    var n = Math.floor(tau / BEAT), ph = (tau - n * BEAT) / BEAT, inBar = ((n % 4) + 4) % 4, barN = Math.floor(n / 4);
    var kick = Math.exp(-ph * 5.5);
    var snare = (inBar === 1 || inBar === 3) ? Math.exp(-ph * 7) : 0;
    var h8 = (((tau / (BEAT / 2)) % 1) + 1) % 1, hat = Math.exp(-h8 * 11);   // the song starts before 0: keep the phase positive
    var c1 = 0.22 + 0.10 * hash(barN * 3.1), c2 = c1 + 0.12 + 0.06 * hash(barN * 7.7), c3 = c2 + 0.10 + 0.05 * hash(barN * 1.3);
    for (var j = 0; j < BINS; j++) {
      var u = j / (BINS - 1), f = Math.abs(u - 0.5) * 2;   // 0 = bass (middle) .. 1 = treble (edges)
      var v = 1.05 * kick * gauss(f, 0.05, 0.09)
            + 0.42 * gauss(f, 0.15, 0.07) * (0.55 + 0.45 * kick)
            + 0.55 * snare * (0.45 + 0.55 * vnoise(j * 0.9 + tau * 31)) * gauss(f, 0.45, 0.16)
            + 0.30 * hat * (0.35 + 0.65 * vnoise(j * 1.7 + tau * 53)) * gauss(f, 0.82, 0.10)
            + 0.36 * (gauss(f, c1, 0.02) + 0.8 * gauss(f, c2, 0.018) + 0.6 * gauss(f, c3, 0.016))
            + 0.09 * vnoise(j * 0.33 + tau * 2.1);
      out[j] = v * (1 - 0.45 * f) * Math.pow(Math.sin(Math.PI * u), 0.4);
    }
    return out;
  }

  function sizeFloor() {
    if (!ctx) return;
    var r = hero.getBoundingClientRect();
    var small = r.width < 700;
    var want = small ? 24 : 40, bins = small ? 52 : 96;
    if (want !== ROWS || bins !== BINS || !rows.length) {
      ROWS = want; BINS = bins; DZ = 8 / ROWS; rows = [];
      for (var k = 0; k < ROWS; k++) rows.push(spectrum(songT - (ROWS - 1 - k) / RPS));
    }
    dpr = Math.min(win.devicePixelRatio || 1, small ? 1.5 : 2);
    W = r.width; H = r.height;
    canvas.width = Math.round(W * dpr); canvas.height = Math.round(H * dpr);
    var st = doc.querySelector(".stage");
    var sr = st ? st.getBoundingClientRect() : null;
    // The horizon sits just above the app's screenshot: far ridges rise behind its top edge, near ones run under it.
    horizon = sr ? sr.top - r.top - 18 : H * 0.6;
    floorY = H + 30;
    cx = W / 2;
    SPAN = Math.max(W * 1.7, 1100);
  }

  function drawFloor(power) {
    if (!ctx || !W) return;
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, W, H);
    var rgb = accent.join(","), small = W < 700;
    var amp = Math.min(small ? 120 : 210, (floorY - horizon) * 0.55) * power;
    var dMax = 1 + ROWS * DZ, depthH = floorY - horizon;
    var bumpW = W * 0.09, bumpK = heroPtr.k, bumpX = heroPtr.x * W;
    for (var k = ROWS - 1; k >= 0; k--) {
      var z = k + 1 - phase, d = 1 + z * DZ;
      var yb = horizon + depthH / d;
      var dn = 1 + Math.max(z - 1, 0) * DZ, ybNear = horizon + depthH / dn;
      var a = Math.pow(clamp(1 - (d - 1) / (dMax - 1), 0, 1), 1.15) * smooth((ROWS - z) / 2.5);
      if (a < 0.01) continue;
      var span = SPAN / d, x0 = cx - span / 2, step = span / (BINS - 1);
      var j0 = Math.max(0, Math.floor((-30 - x0) / step)), j1 = Math.min(BINS - 1, Math.ceil((W + 30 - x0) / step));
      if (j1 <= j0) continue;
      var row = rows[k], ridge = new Path2D();
      ridge.moveTo(x0 + j0 * step, yb);
      for (var j = j0; j <= j1; j++) {
        var x = x0 + j * step;
        var g = bumpK ? Math.exp(-Math.pow((x - bumpX) / bumpW, 2)) * bumpK : 0;
        var h = (row[j] * (1 + 1.5 * g) + 0.22 * g) * amp / Math.pow(d, 0.72);   // far ridges keep more of their height
        ridge.lineTo(x, yb - h);
      }
      var xa = x0 + j0 * step, xb = x0 + j1 * step;
      var body = new Path2D(ridge);
      body.lineTo(xb, yb); body.lineTo(xb, ybNear + 2); body.lineTo(xa, ybNear + 2); body.closePath();
      ctx.fillStyle = BG; ctx.fill(body);
      if (k < 5 && !small) {   // the nearest ridges glow a little
        ctx.strokeStyle = "rgba(" + rgb + "," + (a * 0.09).toFixed(3) + ")"; ctx.lineWidth = 7; ctx.stroke(ridge);
      }
      ctx.strokeStyle = "rgba(" + rgb + "," + (a * 0.85).toFixed(3) + ")";
      ctx.lineWidth = lerp(1.7, 0.7, (d - 1) / (dMax - 1));
      ctx.stroke(ridge);
    }
  }

  // ---- the stage: tilted back, it settles as you scroll; on a desktop it leans toward the pointer ----
  var stage = doc.querySelector(".stage"), stageInner = stage && stage.querySelector(".stage-in");
  var heroPhone = doc.querySelector(".hero-phone");
  var tilt = { x: 0, y: 0 };

  // ---- parallax: screenshots drift a little against the scroll ----
  var drift = $$(".tour .row > .shot, .looks .shot, .together > .wrap > .shot");

  // ---- the news phones open like a fan as they come up ----
  var fan = doc.querySelector(".phones"), fanPhones = fan ? $$(".shot.phone", fan) : [];

  // =================================================================================================================
  // The tour (wide screens): the text scrolls by on the left, one screen stays on the right and changes with it.
  // =================================================================================================================
  var tour = doc.querySelector(".tour-in"), tourScreen = tour && tour.querySelector(".tour-screen");
  var steps = tour ? $$(".step", tour) : [];
  var frame = tourScreen && tourScreen.querySelector(".tour-frame");
  var frameImgs = frame ? $$("img", frame) : [];
  var dots = tourScreen ? $$(".tour-dots i", tourScreen) : [];
  var activeStep = -1;
  function sizeFrame() {
    if (!frame || activeStep < 0 || !wide.matches) { if (frame) frame.style.height = ""; return; }
    var img = frameImgs[activeStep];
    var ratio = (+img.getAttribute("width") || 16) / (+img.getAttribute("height") || 9);
    frame.style.height = (frame.clientWidth / ratio).toFixed(1) + "px";
  }
  function tourUpdate(vh) {
    if (!tour || !wide.matches || !steps.length) return;
    var tr = tour.getBoundingClientRect();
    if (!onScreen(tr, vh, vh)) return;
    var best = 0, bestD = 1e9;
    for (var i = 0; i < steps.length; i++) {
      var r = steps[i].getBoundingClientRect();
      var dd = Math.abs(r.top + r.height / 2 - vh / 2);
      if (dd < bestD) { bestD = dd; best = i; }
      if (dots[i]) dots[i].style.setProperty("--p", clamp((vh / 2 - r.top) / r.height, 0, 1).toFixed(3));
    }
    if (best !== activeStep) {
      activeStep = best;
      steps.forEach(function (s, i) { s.classList.toggle("on", i === best); });
      frameImgs.forEach(function (im, i) { im.classList.toggle("on", i === best); });
      sizeFrame();
    }
  }
  if (tour) {
    var onWide = function () {
      if (!wide.matches) { steps.forEach(function (s) { s.classList.remove("on"); }); activeStep = -1; }
      sizeFrame();
    };
    if (wide.addEventListener) wide.addEventListener("change", onWide);
    win.addEventListener("resize", sizeFrame);
  }

  // =================================================================================================================
  // Words. Headings rise word by word; the statement lights up word by word with the scroll, the current word in the
  // accent, like the app's word-by-word lyrics. The language switch (app.js) replaces their text: they split again.
  // =================================================================================================================
  function segments(text) {
    var lang = root.lang || "en", out = [];
    if (win.Intl && Intl.Segmenter) {
      var it = new Intl.Segmenter(lang, { granularity: "word" }).segment(text);
      var arr = Array.from ? Array.from(it) : [];
      arr.forEach(function (s) { out.push({ s: s.segment, w: !!s.isWordLike, sp: /^\s+$/.test(s.segment) }); });
    } else {
      text.split(/(\s+)/).forEach(function (s) { if (s) out.push({ s: s, w: /\S/.test(s), sp: !/\S/.test(s) }); });
    }
    return out;
  }
  // Words (with the punctuation after them) in spans; spaces stay text, so the text and its wrapping are unchanged.
  function splitWords(el, wrap) {
    var parts = segments(el.textContent), frag = doc.createDocumentFragment(), cur = null, list = [];
    parts.forEach(function (p) {
      if (p.sp) { frag.appendChild(doc.createTextNode(p.s)); cur = null; return; }
      if (!p.w && cur) { cur.textContent += p.s; return; }
      var span = doc.createElement("span");
      span.className = "fw";
      span.textContent = p.s;
      if (wrap) {
        var outer = doc.createElement("span");
        outer.className = "fw-o";
        outer.appendChild(span);
        frag.appendChild(outer);
      } else frag.appendChild(span);
      cur = span; list.push(span);
    });
    el.textContent = "";
    el.appendChild(frag);
    list.forEach(function (s, i) { s.style.setProperty("--i", i); });
    return list;
  }
  function keepSplit(el, wrap, after) {
    var run = function () { var l = splitWords(el, wrap); if (after) after(l); };
    run();
    if ("MutationObserver" in win)
      new MutationObserver(function () { if (!el.querySelector(".fw")) run(); }).observe(el, { childList: true, characterData: true, subtree: true });
  }

  if (!still) {
    // app.js reveals the .reveal ones; a heading inside another revealed block (the gallery's) is revealed here.
    var wio = "IntersectionObserver" in win ? new IntersectionObserver(function (en) {
      en.forEach(function (e) { if (e.isIntersecting) { e.target.classList.add("in"); wio.unobserve(e.target); } });
    }, { rootMargin: "0px 0px -8% 0px" }) : null;
    $$("h2.big").forEach(function (h) {
      h.classList.add("words");
      keepSplit(h, true);
      if (!h.classList.contains("reveal")) { if (wio) wio.observe(h); else h.classList.add("in"); }
    });
  }

  var mani = doc.querySelector(".mani"), maniWords = [], maniLast = -1;
  if (mani) {
    if (still) mani.classList.add("lit");
    else keepSplit(mani, false, function (l) { maniWords = l; maniLast = -1; });
  }
  function maniUpdate(vh) {
    if (!maniWords.length) return;
    var r = mani.getBoundingClientRect();
    if (!onScreen(r, vh, 40)) return;
    // From the first line at 80 % of the screen to the last at 45 %.
    var p = clamp((vh * 0.8 - r.top) / (r.height + vh * 0.35), 0, 1);
    var at = p * (maniWords.length + 0.6);
    var q = Math.round(at * 20);
    if (q === maniLast) return;
    maniLast = q;
    for (var i = 0; i < maniWords.length; i++) {
      var k = clamp(at - i, 0, 1), w = maniWords[i];
      w.style.opacity = (0.14 + 0.86 * k).toFixed(3);
      w.classList.toggle("cur", at > i && at < i + 1.4);
    }
  }

  // =================================================================================================================
  // One frame loop for everything that follows the scroll or the pointer.
  // =================================================================================================================
  var tickerTrack = doc.querySelector(".ticker-track"), tickerX = 0, tickerHalf = 0, tickerHover = false, tickerSpeed = 0;
  var aura = null;
  var lastSY = win.scrollY || 0, scrollVel = 0;
  var frameN = 0, t0 = performance.now(), tPrev = t0;

  function tick(now) {
    var t = (now - t0) / 1000, dt = clamp((now - tPrev) / 1000, 0, 0.05);
    tPrev = now; frameN++;
    var vh = win.innerHeight, sy = win.scrollY || win.pageYOffset;
    scrollVel = lerp(scrollVel, dt > 0 ? (sy - lastSY) / dt : 0, 0.12);
    lastSY = sy;

    if (bar) {
      var max = root.scrollHeight - vh;
      bar.firstChild.style.transform = "scaleX(" + (max > 0 ? clamp(sy / max, 0, 1) : 0).toFixed(4) + ")";
    }

    heroPtr.x = lerp(heroPtr.x, heroPtr.tx, 0.07); heroPtr.k = lerp(heroPtr.k, heroPtr.tk, 0.05);

    if (stageInner && !still) {
      var r = stage.getBoundingClientRect();
      var p = clamp(1 - (r.top - vh * 0.18) / (vh * 0.75), 0, 1);   // 0 below the fold .. 1 settled
      var e = easeOut(p);
      var inHero = heroPtr.tk;
      tilt.x = lerp(tilt.x, finePointer ? (ptr.y / vh - 0.5) * -3 * inHero : 0, 0.08);
      tilt.y = lerp(tilt.y, finePointer ? (heroPtr.tx - 0.5) * 4 * inHero : 0, 0.08);
      stageInner.style.transform = "perspective(2200px) rotateX(" + (lerp(16, 0, e) + tilt.x).toFixed(2) + "deg) rotateY(" +
        tilt.y.toFixed(2) + "deg) scale(" + lerp(0.9, 1, e).toFixed(4) + ")";
      if (heroPhone) heroPhone.style.transform = "translate3d(0," + lerp(70, 0, e).toFixed(1) + "px,0) rotate(" + lerp(6, -2, e).toFixed(2) + "deg)";
    }

    if (!still) {
      for (var i = 0; i < drift.length; i++) {
        var d = drift[i].getBoundingClientRect();
        if (!d.height || !onScreen(d, vh)) continue;
        var c = (d.top + d.height / 2 - vh / 2) / vh;   // -1 .. 1 across the screen
        drift[i].style.transform = "translate3d(0," + (c * -26).toFixed(1) + "px,0)";
      }
      if (fanPhones.length === 2) {
        var fr = fan.getBoundingClientRect();
        if (onScreen(fr, vh)) {
          var fe = easeOut(1 - (fr.top - vh * 0.15) / (vh * 0.85));
          fanPhones[0].style.transform = "perspective(1400px) translateX(" + lerp(60, 0, fe).toFixed(1) + "px) rotateY(" + lerp(38, 12, fe).toFixed(2) + "deg) rotateZ(" + lerp(-7, -2, fe).toFixed(2) + "deg)";
          fanPhones[1].style.transform = "perspective(1400px) translateX(" + lerp(-60, 0, fe).toFixed(1) + "px) rotateY(" + lerp(-38, -12, fe).toFixed(2) + "deg) rotateZ(" + lerp(7, 2, fe).toFixed(2) + "deg)";
          fan.style.setProperty("--sheen", lerp(-80, 120, fe).toFixed(1) + "%");
        }
      }
      if (tickerTrack && tickerHalf) {
        var want = tickerHover ? 0 : 46 + Math.min(900, Math.abs(scrollVel) * 0.7);
        tickerSpeed = lerp(tickerSpeed, want, 0.08);
        tickerX -= tickerSpeed * dt;
        if (tickerX <= -tickerHalf) tickerX += tickerHalf;
        tickerTrack.style.transform = "translate3d(" + tickerX.toFixed(1) + "px,0,0)";
      }
      if (aura && ptr.seen) {
        ptr.sx = lerp(ptr.sx < -9e3 ? ptr.x : ptr.sx, ptr.x, 0.12); ptr.sy = lerp(ptr.sy < -9e3 ? ptr.y : ptr.sy, ptr.y, 0.12);
        aura.style.transform = "translate3d(" + (ptr.sx - 300).toFixed(1) + "px," + (ptr.sy - 300).toFixed(1) + "px,0)";
      }
    }

    tourUpdate(vh);
    maniUpdate(vh);

    if (ctx && heroVisible && !doc.hidden) {
      if (frameN % 12 === 0) readAccent();
      if (!still) {
        // The song runs on; scrolling plays it faster.
        var speed = 1 + Math.min(3, Math.abs(scrollVel) / 700);
        songT += dt * speed;
        phase += dt * RPS * speed;
        while (phase >= 1) { phase -= 1; rows.shift(); rows.push(spectrum(songT)); }
      }
      drawFloor(still ? 1 : smooth((t - 0.25) / 1.8));
    }
    if (!still) requestAnimationFrame(tick);
  }

  if (ctx) {
    sizeFloor();
    win.addEventListener("resize", sizeFloor);
    win.addEventListener("load", sizeFloor);
    if ("IntersectionObserver" in win)
      new IntersectionObserver(function (en) { heroVisible = en[0].isIntersecting; }).observe(hero);
  }
  if (hero && finePointer) {
    hero.addEventListener("pointermove", function (e) {
      var r = hero.getBoundingClientRect();
      heroPtr.tx = (e.clientX - r.left) / r.width; heroPtr.tk = 1;
    });
    hero.addEventListener("pointerleave", function () { heroPtr.tk = 0; });
  }
  if (still) {   // still frames: drawn once, and again when the page scrolls (the tour and the bar follow it)
    if (stageInner) stageInner.style.transform = "none";
    var queued = false;
    var again = function () { if (!queued) { queued = true; requestAnimationFrame(function (n) { queued = false; tick(n); }); } };
    win.addEventListener("scroll", again, { passive: true });
    win.addEventListener("resize", again);
    win.addEventListener("load", again);
  }
  requestAnimationFrame(tick);

  // ---- the ticker: a second copy of its words, so the loop has no seam; driven by the frame loop ----
  if (tickerTrack) {
    tickerTrack.innerHTML += tickerTrack.innerHTML;
    if (!still) {
      tickerTrack.classList.add("js");
      var measure = function () {
        var gap = parseFloat(getComputedStyle(tickerTrack).columnGap) || 0;
        tickerHalf = (tickerTrack.scrollWidth + gap) / 2;
      };
      measure();
      win.addEventListener("resize", measure);
      if (doc.fonts && doc.fonts.ready) doc.fonts.ready.then(measure);
      var tk = tickerTrack.parentNode;
      tk.addEventListener("pointerenter", function () { tickerHover = true; });
      tk.addEventListener("pointerleave", function () { tickerHover = false; });
    }
  }

  // ---- a soft light that follows the pointer over the page ----
  if (finePointer && !still) {
    aura = doc.createElement("div");
    aura.className = "aura";
    aura.setAttribute("aria-hidden", "true");
    doc.body.appendChild(aura);
    doc.addEventListener("pointermove", function () { aura.classList.add("on"); }, { once: true, passive: true });
    doc.documentElement.addEventListener("pointerleave", function () { aura.classList.remove("on"); });
    doc.documentElement.addEventListener("pointerenter", function () { aura.classList.add("on"); });
  }

  // ---- counters: the facts count up the first time they are seen ----
  var counters = doc.querySelectorAll("[data-count]");
  if (counters.length && "IntersectionObserver" in win && !still) {
    var co = new IntersectionObserver(function (entries) {
      entries.forEach(function (en) {
        if (!en.isIntersecting) return;
        co.unobserve(en.target);
        var el = en.target, to = +el.getAttribute("data-count"), start = performance.now(), dur = 1400;
        (function run(now) {
          var k = clamp((now - start) / dur, 0, 1);
          el.textContent = Math.round(to * (1 - Math.pow(1 - k, 4)));
          if (k < 1) requestAnimationFrame(run);
        })(start);
      });
    }, { threshold: 0.6 });
    counters.forEach(function (el) { el.textContent = "0"; co.observe(el); });
  }

  // ---- section labels decode the first time they are seen (Latin and Cyrillic; other scripts just appear) ----
  var GLYPHS = "ABCDEFGHJKLMNPQRSTUVWXYZ0123456789#%&*+=/<>";
  function decode(el) {
    var final = el.textContent, n = final.length, start = performance.now(), dur = 520 + n * 18, last = null;
    if (!n || /[֐-ࣿ฀-࿿　-鿿가-힯]/.test(final)) return;
    (function run(now) {
      if (last !== null && el.textContent !== last) return;   // the language changed meanwhile: leave it
      var k = clamp((now - start) / dur, 0, 1), done = Math.floor(easeOut(k) * n), out = "";
      for (var i = 0; i < n; i++) {
        var ch = final.charAt(i);
        out += (i < done || ch === " " || ch === "·") ? ch : GLYPHS.charAt((Math.random() * GLYPHS.length) | 0);
      }
      el.textContent = last = (k >= 1 ? final : out);
      if (k < 1) requestAnimationFrame(run);
    })(start);
  }
  if (!still && "IntersectionObserver" in win) {
    var dio = new IntersectionObserver(function (entries) {
      entries.forEach(function (en) { if (en.isIntersecting) { dio.unobserve(en.target); decode(en.target); } });
    }, { threshold: 1 });
    $$("p.tag").forEach(function (el) { dio.observe(el); });
  }

  // ---- light that follows the pointer over cards, and the cards lean toward it ----
  if (finePointer) {
    doc.addEventListener("pointermove", function (e) {
      var card = e.target.closest && e.target.closest(".card, .f, .dl, .privacy-in");
      if (!card) return;
      var r = card.getBoundingClientRect();
      card.style.setProperty("--mx", (e.clientX - r.left) + "px");
      card.style.setProperty("--my", (e.clientY - r.top) + "px");
    }, { passive: true });
  }
  if (finePointer && !still) {
    $$(".card, .dl").forEach(function (c) {
      c.addEventListener("pointerenter", function () { c.style.transitionDelay = "0ms"; c.classList.add("tilting"); });
      c.addEventListener("pointermove", function (e) {
        var r = c.getBoundingClientRect();
        var x = (e.clientX - r.left) / r.width - 0.5, y = (e.clientY - r.top) / r.height - 0.5;
        c.style.transform = "perspective(900px) rotateX(" + (-y * 6).toFixed(2) + "deg) rotateY(" + (x * 7).toFixed(2) + "deg) translateY(-4px)";
      });
      c.addEventListener("pointerleave", function () { c.style.transform = ""; c.classList.remove("tilting"); });
    });

    // ---- magnetic call-to-action buttons ----
    $$(".btn-lg, .nav .btn-primary").forEach(function (b) {
      b.addEventListener("pointermove", function (e) {
        var r = b.getBoundingClientRect();
        var dx = e.clientX - (r.left + r.width / 2), dy = e.clientY - (r.top + r.height / 2);
        b.style.transform = "translate(" + (dx * 0.14).toFixed(1) + "px," + (dy * 0.22).toFixed(1) + "px)";
      });
      b.addEventListener("pointerleave", function () { b.style.transform = ""; });
    });
  }

  // ---- the gallery bends like a wide screen: slides beside the middle one turn toward you ----
  var gTrack = doc.getElementById("gTrack");
  if (gTrack && !still) {
    var gSlides = $$(".g-slide", gTrack), gQueued = false;
    gTrack.classList.add("bend");
    var gBend = function () {
      gQueued = false;
      var tr = gTrack.getBoundingClientRect(), mid = tr.left + tr.width / 2;
      gSlides.forEach(function (s) {
        var r = s.getBoundingClientRect();
        if (!r.width) return;
        var c = clamp((r.left + r.width / 2 - mid) / r.width, -1.6, 1.6);
        s.style.transform = "perspective(1800px) rotateY(" + (c * -11).toFixed(2) + "deg) scale(" + (1 - Math.min(Math.abs(c), 1) * 0.07).toFixed(3) + ")";
      });
    };
    gTrack.addEventListener("scroll", function () { if (!gQueued) { gQueued = true; requestAnimationFrame(gBend); } }, { passive: true });
    win.addEventListener("resize", gBend);
    win.addEventListener("load", gBend);
    gBend();
  }

  // ---- the footer's wordmark: letters rise and light up near the pointer ----
  var mark = doc.querySelector(".foot-mark");
  if (mark) {
    var word = mark.textContent;
    mark.textContent = "";
    var letters = word.split("").map(function (ch) {
      var s = doc.createElement("span");
      s.className = "fl";
      s.textContent = ch;
      mark.appendChild(s);
      return s;
    });
    if (finePointer && !still) {
      var foot = mark.parentNode;
      foot.addEventListener("pointermove", function (e) {
        letters.forEach(function (s) {
          var r = s.getBoundingClientRect();
          var dx = (e.clientX - (r.left + r.width / 2)) / Math.max(90, r.width * 1.4);
          s.style.setProperty("--hot", Math.exp(-dx * dx).toFixed(3));
        });
      }, { passive: true });
      foot.addEventListener("pointerleave", function () { letters.forEach(function (s) { s.style.setProperty("--hot", "0"); }); });
    }
  }

  // ---- GitHub stars beside the GitHub link ----
  var stars = doc.querySelector(".js-stars");
  if (stars && win.fetch && location.protocol !== "file:") {
    fetch("https://api.github.com/repos/shadesofdeath/ShadeTube", { headers: { Accept: "application/vnd.github+json" } })
      .then(function (r) { return r.ok ? r.json() : null; })
      .then(function (repo) {
        if (!repo || !repo.stargazers_count) return;
        var n = repo.stargazers_count;
        stars.textContent = n >= 1000 ? (n / 1000).toFixed(n >= 10000 ? 0 : 1).replace(/\.0$/, "") + "k" : String(n);
        stars.hidden = false;
        stars.parentNode.classList.add("has-stars");
      })
      .catch(function () {});
  }
})();
