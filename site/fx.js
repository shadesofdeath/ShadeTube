// ShadeTube site: motion. The hero's sound waves, the stage that settles as you scroll, the edge light, counters,
// light that follows the pointer, magnetic buttons, the reading progress bar. No dependencies; everything stands still
// with "reduce motion", and the canvas sleeps while it is off screen or the tab is hidden.
(function () {
  "use strict";
  var doc = document, root = doc.documentElement, win = window;
  var still = win.matchMedia && win.matchMedia("(prefers-reduced-motion: reduce)").matches;
  var finePointer = win.matchMedia && win.matchMedia("(hover: hover) and (pointer: fine)").matches;
  var clamp = function (v, a, b) { return Math.max(a, Math.min(b, v)); };
  var lerp = function (a, b, t) { return a + (b - a) * t; };

  // ---- the accent, as the canvas needs it (rgb), refreshed while a swatch's transition runs ----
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

  // ---- hero: sound waves on a canvas ----
  var hero = doc.querySelector(".hero"), canvas = doc.querySelector(".waves");
  var ctx = canvas && canvas.getContext && canvas.getContext("2d");
  var W = 0, H = 0, dpr = 1, base = 0, heroVisible = true;
  var mouse = { x: 0.5, y: 0.5, tx: 0.5, ty: 0.5, in: 0, tin: 0 };
  var WAVES = finePointer ? [
    { a: 46, f: 1.6, s: 0.22, o: 0.0, w: 2.2, al: 0.55 },
    { a: 34, f: 2.3, s: -0.17, o: 1.7, w: 1.4, al: 0.30 },
    { a: 58, f: 1.1, s: 0.12, o: 3.1, w: 1.1, al: 0.20 },
    { a: 26, f: 3.1, s: 0.28, o: 4.4, w: 1.0, al: 0.16 },
    { a: 70, f: 0.8, s: -0.09, o: 5.6, w: 0.9, al: 0.12 }
  ] : [
    { a: 34, f: 1.6, s: 0.22, o: 0.0, w: 2.0, al: 0.5 },
    { a: 26, f: 2.4, s: -0.17, o: 1.7, w: 1.2, al: 0.26 },
    { a: 44, f: 1.1, s: 0.12, o: 3.1, w: 1.0, al: 0.16 }
  ];
  function sizeCanvas() {
    if (!ctx) return;
    var r = hero.getBoundingClientRect();
    dpr = Math.min(win.devicePixelRatio || 1, 2);
    W = r.width; H = r.height;
    canvas.width = Math.round(W * dpr); canvas.height = Math.round(H * dpr);
    var stage = doc.querySelector(".stage");
    // The waves run just above the screenshot, behind its top edge.
    base = stage ? stage.getBoundingClientRect().top - r.top + 40 : H * 0.62;
  }
  function drawWaves(t) {
    if (!ctx || !W) return;
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, W, H);
    var rgb = accent.join(",");
    var step = W > 900 ? 6 : 8;
    for (var i = 0; i < WAVES.length; i++) {
      var wv = WAVES[i];
      ctx.beginPath();
      for (var x = -step; x <= W + step; x += step) {
        var u = x / W;
        // An envelope like a song's: loud in the middle, quiet at the edges; the pointer turns it up where it is.
        var env = Math.pow(Math.sin(Math.PI * clamp(u, 0, 1)), 1.6);
        var near = Math.exp(-Math.pow((u - mouse.x) * 3.2, 2)) * mouse.in;
        var amp = wv.a * (0.55 + 0.45 * env + 0.9 * near);
        var y = base + amp * (Math.sin(u * Math.PI * 2 * wv.f + t * wv.s * 6 + wv.o) * 0.7 +
                              Math.sin(u * Math.PI * 2 * wv.f * 2.3 - t * wv.s * 4 + wv.o * 1.3) * 0.3);
        if (x === -step) ctx.moveTo(x, y); else ctx.lineTo(x, y);
      }
      if (i === 0) {   // the lead wave gets a soft glow: the same line, wide and faint, under it
        ctx.strokeStyle = "rgba(" + rgb + ",0.10)"; ctx.lineWidth = 12; ctx.stroke();
      }
      ctx.strokeStyle = "rgba(" + rgb + "," + wv.al + ")";
      ctx.lineWidth = wv.w;
      ctx.stroke();
    }
  }

  // ---- the stage: tilted back, it settles as you scroll; on a desktop it leans toward the pointer ----
  var stage = doc.querySelector(".stage"), stageInner = stage && stage.querySelector(".stage-in");
  var phone = doc.querySelector(".hero-phone");
  var tilt = { x: 0, y: 0 };

  // ---- parallax: tour screenshots drift a little against the scroll ----
  var drift = Array.prototype.slice.call(doc.querySelectorAll(".tour .shot, .looks .shot, .together > .wrap > .shot"));

  var frame = 0, t0 = performance.now();
  function tick(now) {
    var t = (now - t0) / 1000;
    frame++;
    var vh = win.innerHeight, sy = win.scrollY || win.pageYOffset;

    if (bar) {
      var max = root.scrollHeight - vh;
      bar.firstChild.style.transform = "scaleX(" + (max > 0 ? clamp(sy / max, 0, 1) : 0).toFixed(4) + ")";
    }

    mouse.x = lerp(mouse.x, mouse.tx, 0.06); mouse.y = lerp(mouse.y, mouse.ty, 0.06); mouse.in = lerp(mouse.in, mouse.tin, 0.05);

    if (stageInner && !still) {
      var r = stage.getBoundingClientRect();
      var p = clamp(1 - (r.top - vh * 0.18) / (vh * 0.75), 0, 1);   // 0 below the fold .. 1 settled
      var e = 1 - Math.pow(1 - p, 3);
      tilt.x = lerp(tilt.x, finePointer ? (mouse.ty - 0.5) * -3 * mouse.in : 0, 0.08);
      tilt.y = lerp(tilt.y, finePointer ? (mouse.tx - 0.5) * 4 * mouse.in : 0, 0.08);
      stageInner.style.transform = "perspective(2200px) rotateX(" + (lerp(16, 0, e) + tilt.x).toFixed(2) + "deg) rotateY(" +
        tilt.y.toFixed(2) + "deg) scale(" + lerp(0.9, 1, e).toFixed(4) + ")";
      if (phone) phone.style.transform = "translate3d(0," + lerp(70, 0, e).toFixed(1) + "px,0) rotate(" + lerp(6, -2, e).toFixed(2) + "deg)";
    }

    if (!still) {
      for (var i = 0; i < drift.length; i++) {
        var d = drift[i].getBoundingClientRect();
        if (d.bottom < 0 || d.top > vh) continue;
        var c = (d.top + d.height / 2 - vh / 2) / vh;   // -1 .. 1 across the screen
        drift[i].style.transform = "translate3d(0," + (c * -26).toFixed(1) + "px,0)";
      }
    }

    if (ctx && heroVisible && !doc.hidden) {
      if (frame % 12 === 0) readAccent();
      drawWaves(still ? 0 : t);
    }
    if (!still || frame < 2) requestAnimationFrame(tick);
  }

  if (ctx) {
    sizeCanvas();
    win.addEventListener("resize", sizeCanvas);
    win.addEventListener("load", sizeCanvas);
    if ("IntersectionObserver" in win)
      new IntersectionObserver(function (en) { heroVisible = en[0].isIntersecting; }).observe(hero);
  }
  if (hero && finePointer) {
    hero.addEventListener("pointermove", function (e) {
      var r = hero.getBoundingClientRect();
      mouse.tx = (e.clientX - r.left) / r.width; mouse.ty = (e.clientY - r.top) / r.height; mouse.tin = 1;
    });
    hero.addEventListener("pointerleave", function () { mouse.tin = 0; });
  }
  if (still) {   // one still frame: waves drawn, the stage flat, the bar where the page is
    if (stageInner) stageInner.style.transform = "none";
    win.addEventListener("scroll", function () { requestAnimationFrame(tick); }, { passive: true });
  }
  requestAnimationFrame(tick);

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

  // ---- light that follows the pointer over cards ----
  if (finePointer) {
    doc.addEventListener("pointermove", function (e) {
      var card = e.target.closest && e.target.closest(".card, .f, .dl, .privacy-in");
      if (!card) return;
      var r = card.getBoundingClientRect();
      card.style.setProperty("--mx", (e.clientX - r.left) + "px");
      card.style.setProperty("--my", (e.clientY - r.top) + "px");
    }, { passive: true });
  }

  // ---- magnetic call-to-action buttons ----
  if (finePointer && !still) {
    doc.querySelectorAll(".btn-lg, .nav .btn-primary").forEach(function (b) {
      b.addEventListener("pointermove", function (e) {
        var r = b.getBoundingClientRect();
        var dx = e.clientX - (r.left + r.width / 2), dy = e.clientY - (r.top + r.height / 2);
        b.style.transform = "translate(" + (dx * 0.14).toFixed(1) + "px," + (dy * 0.22).toFixed(1) + "px)";
      });
      b.addEventListener("pointerleave", function () { b.style.transform = ""; });
    });
  }

  // ---- the ticker: a second copy of its words, so the loop has no seam ----
  doc.querySelectorAll(".ticker-track").forEach(function (track) {
    var copy = track.innerHTML;
    track.innerHTML = copy + copy;
  });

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
