/* VirtualSlop / vslop - page behaviour. Renders everything status-related
 * from window.VSLOP_STATUS (docs/status.js). No dependencies. */
(function () {
  "use strict";

  var S = window.VSLOP_STATUS || null;
  var doc = document;

  /* ------------------------------------------------------------ helpers */
  function el(tag, cls, text) {
    var e = doc.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined && text !== null) e.textContent = text;
    return e;
  }

  /* Plain text in, DOM out. `backticks` become <code>. Nothing else is markup. */
  function rich(parent, text) {
    var parts = String(text || "").split("`");
    for (var i = 0; i < parts.length; i++) {
      if (!parts[i]) continue;
      if (i % 2 === 1) parent.appendChild(el("code", null, parts[i]));
      else parent.appendChild(doc.createTextNode(parts[i]));
    }
    return parent;
  }

  function info(key) {
    var d = S && S.statuses && S.statuses[key];
    return d || { label: key || "unset", tone: "mute", meaning: "" };
  }

  /* A badge. With `why` (status.js: why the item has this status) the badge
   * gets an explanation - the status meaning, then the why - shown on hover,
   * on keyboard focus and on a tap (setupTips()), and read by screen readers
   * from visually hidden text inside the badge. Without one, the meaning is
   * the badge's plain title tooltip, as before. */
  function badge(key, why) {
    var d = info(key);
    var b = el("span", "badge t-" + d.tone, d.label);
    if (!why) {
      if (d.meaning) b.title = d.meaning;
      return b;
    }
    b.className += " has-tip";
    b.tabIndex = 0;
    b.setAttribute("data-tip-head", d.meaning || "");
    b.setAttribute("data-tip-why", why);
    b.appendChild(el("span", "vh", ". " + (d.meaning ? d.meaning + " " : "") + why));
    return b;
  }

  function byId(id) { return doc.getElementById(id); }

  function count(list, key) {
    var n = 0;
    for (var i = 0; i < list.length; i++) if (list[i].status === key) n++;
    return n;
  }

  function stageLabel(st) {
    return /^[0-9]/.test(st.id) ? "Stage " + st.id : st.title;
  }

  /* ----------------------------------------------------------- renderers */
  function renderUpdated() {
    var nodes = doc.querySelectorAll("[data-updated]");
    for (var i = 0; i < nodes.length; i++) nodes[i].textContent = S.lastUpdated;
  }

  function renderHeadline() {
    var box = byId("status-headline");
    if (!box) return;
    var h = S.headline;
    box.textContent = "";
    var top = el("div");
    top.appendChild(badge(h.status, h.why));
    box.appendChild(top);
    box.appendChild(el("h2", null, h.title));
    box.appendChild(rich(el("p"), h.detail));
    var next = el("p", "next");
    next.appendChild(el("b", null, "Next step"));
    rich(next, h.nextStep);
    box.appendChild(next);
  }

  function renderRail() {
    var box = byId("stage-rail");
    if (!box) return;
    box.textContent = "";
    S.stages.forEach(function (st) {
      var d = info(st.status);
      var a = el("a", "t-" + d.tone);
      a.href = "progress.html#stage-" + st.id;
      if (S.headline && S.headline.currentStage === st.id) a.className += " current";
      a.title = d.label + ": " + (st.why || d.meaning || "");
      a.appendChild(el("span", "n", /^[0-9]/.test(st.id) ? "Stage " + st.id : "Beyond"));
      a.appendChild(el("span", "t", st.title));
      a.appendChild(el("span", "s", d.label));
      box.appendChild(a);
    });
  }

  function evidenceTable(box, compact) {
    box.textContent = "";
    var wrap = el("div", "tablewrap");
    var table = el("table");
    var thead = el("thead");
    var hr = el("tr");
    ["Check", "Where", "Result", "Last run"].forEach(function (t) { hr.appendChild(el("th", null, t)); });
    thead.appendChild(hr);
    table.appendChild(thead);
    var tb = el("tbody");
    [[true, "On the real target: Windows + Windows Hypervisor Platform"],
     [false, "Off target: Linux-side checks (say nothing about the WHP layer)"]].forEach(function (g) {
      var gr = el("tr", "group");
      var gh = el("th", null, g[1]);
      gh.colSpan = 4;
      gh.scope = "colgroup";
      gr.appendChild(gh);
      tb.appendChild(gr);
      S.evidence.forEach(function (ev) {
        if (!!ev.target !== g[0]) return;
        var tr = el("tr");
        var td = el("td");
        rich(td, ev.what);
        if (ev.note && !compact) td.appendChild(rich(el("span", "sub"), ev.note));
        tr.appendChild(td);
        tr.appendChild(el("td", null, ev.where));
        var ts = el("td", "nowrap");
        ts.appendChild(badge(ev.status));
        tr.appendChild(ts);
        tr.appendChild(el("td", "nowrap mono small", ev.date || "—"));
        tb.appendChild(tr);
      });
    });
    table.appendChild(tb);
    wrap.appendChild(table);
    box.appendChild(wrap);
  }

  function renderEvidence() {
    var full = byId("evidence");
    if (full) evidenceTable(full, false);
    var compact = byId("evidence-compact");
    if (compact) evidenceTable(compact, true);
  }

  function renderFeatures() {
    var box = byId("features");
    if (!box || !S.features) return;
    box.textContent = "";
    var wrap = el("div", "tablewrap");
    var table = el("table", "features");
    var thead = el("thead");
    var hr = el("tr");
    ["Feature", "Windows host (WHP)", "Linux host (KVM)"].forEach(function (t) { hr.appendChild(el("th", null, t)); });
    thead.appendChild(hr);
    table.appendChild(thead);
    var tb = el("tbody");
    S.features.forEach(function (f) {
      var tr = el("tr");
      var td = el("td");
      td.appendChild(el("b", null, f.name));
      if (f.detail) td.appendChild(rich(el("span", "sub"), f.detail));
      tr.appendChild(td);
      [f.win, f.linux].forEach(function (k) {
        var c = el("td", "nowrap");
        c.appendChild(badge(k));
        tr.appendChild(c);
      });
      tb.appendChild(tr);
    });
    table.appendChild(tb);
    wrap.appendChild(table);
    box.appendChild(wrap);
  }

  function rowList(list, textKey) {
    var ul = el("ul", "rows");
    list.forEach(function (it) {
      var li = el("li");
      li.appendChild(rich(el("span", "what"), it[textKey]));
      var st = el("span", "st");
      st.appendChild(badge(it.status, it.why));
      li.appendChild(st);
      if (it.note) li.appendChild(rich(el("span", "why"), it.note));
      ul.appendChild(li);
    });
    return ul;
  }

  function renderStages() {
    var box = byId("stages");
    if (!box) return;
    box.textContent = "";
    S.stages.forEach(function (st) {
      var sec = el("section", "stage");
      sec.id = "stage-" + st.id;
      if (S.headline && S.headline.currentStage === st.id) sec.className += " current";

      var head = el("div", "stage-head");
      head.appendChild(el("span", "n", stageLabel(st)));
      head.appendChild(el("h3", null, st.title));
      head.appendChild(badge(st.status, st.why));
      if (st.summary) head.appendChild(rich(el("p"), st.summary));
      if (st.note) head.appendChild(rich(el("p", "stnote"), st.note));
      sec.appendChild(head);

      var body = el("div", "stage-body");
      if (st.items && st.items.length) {
        var h = el("h4", null, "Work items ");
        var c = [];
        ["done", "in-progress", "drafted", "blocked", "not-started", "unknown"].forEach(function (k) {
          var n = count(st.items, k);
          if (n) c.push(n + " " + info(k).label.toLowerCase());
        });
        h.appendChild(el("span", "counts", "· " + c.join(" · ")));
        body.appendChild(h);
        body.appendChild(rowList(st.items, "title"));
      }
      if (st.tests && st.tests.length) {
        body.appendChild(el("h4", null, "Acceptance tests"));
        body.appendChild(rowList(st.tests, "text"));
      }
      sec.appendChild(body);
      box.appendChild(sec);
    });
  }

  function renderIssues() {
    var box = byId("issues");
    if (!box) return;
    box.textContent = "";
    var ul = el("ul", "issues");
    S.issues.forEach(function (is) {
      var li = el("li");
      var ih = el("div", "ih");
      ih.appendChild(rich(el("b"), is.title));
      ih.appendChild(badge(is.status));
      if (is.source) ih.appendChild(el("span", "src", is.source));
      li.appendChild(ih);
      if (is.note) li.appendChild(rich(el("p"), is.note));
      ul.appendChild(li);
    });
    box.appendChild(ul);
  }

  function renderLegend() {
    var box = byId("legend");
    if (!box) return;
    box.textContent = "";
    var keys = (box.getAttribute("data-keys") || "").split(/\s+/);
    keys.forEach(function (k) {
      if (!k) return;
      var li = el("li");
      li.appendChild(badge(k));
      li.appendChild(el("span", null, info(k).meaning));
      box.appendChild(li);
    });
  }

  /* <span data-status-ref="2.pic"></span> -> badge for that roadmap item */
  function renderRefs() {
    var map = {};
    S.stages.forEach(function (st) {
      map["stage:" + st.id] = st;
      (st.items || []).forEach(function (it) { if (it.id) map[it.id] = it; });
    });
    var nodes = doc.querySelectorAll("[data-status-ref]");
    for (var i = 0; i < nodes.length; i++) {
      var ref = map[nodes[i].getAttribute("data-status-ref")];
      nodes[i].textContent = "";
      nodes[i].appendChild(ref ? badge(ref.status, ref.why) : badge("unknown"));
    }
  }

  /* ------------------------------------------------------------ tooltips */
  /* One shared bubble for every badge with a `why`. Placed with fixed
   * coordinates, so the stage boxes and table wrappers cannot clip it.
   * Shown on mouse hover and on focus (Tab, or a tap on a touch screen);
   * Escape, a scroll, or leaving the badge hides it. Screen readers get the
   * same text from the badge itself, so the bubble is aria-hidden. */
  function setupTips() {
    var tip = el("div", "tipbox");
    tip.setAttribute("aria-hidden", "true");
    tip.hidden = true;
    doc.body.appendChild(tip);
    var owner = null;

    function show(b) {
      owner = b;
      tip.textContent = "";
      var head = b.getAttribute("data-tip-head");
      if (head) tip.appendChild(el("span", "tiphead", head));
      tip.appendChild(rich(el("span"), b.getAttribute("data-tip-why")));
      tip.hidden = false;
      var r = b.getBoundingClientRect();
      var w = tip.offsetWidth, h = tip.offsetHeight;
      var vw = doc.documentElement.clientWidth, vh = doc.documentElement.clientHeight;
      var left = Math.max(8, Math.min(r.left, vw - w - 8));
      var top = r.bottom + 6;
      if (top + h > vh - 8 && r.top - h - 6 >= 8) top = r.top - h - 6;
      tip.style.left = left + "px";
      tip.style.top = top + "px";
    }
    function hide(b) {
      if (b && b !== owner) return;
      owner = null;
      tip.hidden = true;
    }
    function tipOf(t) {
      return t && t.closest ? t.closest(".badge.has-tip") : null;
    }
    doc.addEventListener("mouseover", function (e) { var b = tipOf(e.target); if (b && b !== owner) show(b); });
    doc.addEventListener("mouseout", function (e) {
      var b = tipOf(e.target);
      if (b && !b.contains(e.relatedTarget) && doc.activeElement !== b) hide(b);
    });
    doc.addEventListener("focusin", function (e) { var b = tipOf(e.target); if (b) show(b); });
    doc.addEventListener("focusout", function (e) { var b = tipOf(e.target); if (b) hide(b); });
    doc.addEventListener("keydown", function (e) {
      if ((e.key === "Escape" || e.key === "Esc") && owner) hide(owner);
    });
    window.addEventListener("scroll", function () { if (owner) hide(owner); }, { passive: true });
    window.addEventListener("resize", function () { if (owner) hide(owner); });
  }

  /* --------------------------------------------------------------- theme */
  function setupTheme() {
    var btn = byId("theme-btn");
    if (!btn) return;
    var root = doc.documentElement;
    function current() {
      var forced = root.getAttribute("data-theme");
      if (forced) return forced;
      return window.matchMedia && window.matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light";
    }
    function label() {
      var next = current() === "dark" ? "light" : "dark";
      btn.textContent = next;
      btn.setAttribute("aria-label", "Switch to " + next + " theme");
    }
    btn.addEventListener("click", function () {
      var next = current() === "dark" ? "light" : "dark";
      root.setAttribute("data-theme", next);
      try { localStorage.setItem("vslop-theme", next); } catch (e) { /* file:// or blocked storage */ }
      label();
    });
    label();
    btn.hidden = false;
  }

  /* ------------------------------------------------------ contents spy */
  function setupToc() {
    var links = doc.querySelectorAll(".toc a[href^='#']");
    if (!links.length || !("IntersectionObserver" in window)) return;
    var byHash = {};
    var targets = [];
    for (var i = 0; i < links.length; i++) {
      var id = links[i].getAttribute("href").slice(1);
      var t = byId(id);
      if (t) { byHash[id] = links[i]; targets.push(t); }
    }
    var visible = {};
    var io = new IntersectionObserver(function (entries) {
      entries.forEach(function (e) { visible[e.target.id] = e.isIntersecting; });
      var on = null;
      for (var j = 0; j < targets.length; j++) if (visible[targets[j].id]) { on = targets[j].id; break; }
      if (!on) return;
      for (var k in byHash) byHash[k].classList.toggle("on", k === on);
    }, { rootMargin: "-15% 0px -55% 0px" });
    targets.forEach(function (t) { io.observe(t); });
  }

  /* ----------------------------------------------------------------- go */
  setupTheme();
  setupToc();
  if (!S) {
    var miss = doc.querySelectorAll("[data-needs-status]");
    for (var i = 0; i < miss.length; i++) {
      miss[i].textContent = "Status data could not be loaded (status.js is missing or has a syntax error).";
    }
    return;
  }
  setupTips();
  renderUpdated();
  renderHeadline();
  renderRail();
  renderFeatures();
  renderEvidence();
  renderStages();
  renderIssues();
  renderLegend();
  renderRefs();

  /* Stage sections are created after load; honour a #stage-N link now. */
  if (location.hash && /^#stage-/.test(location.hash)) {
    var target = byId(location.hash.slice(1));
    if (target) target.scrollIntoView();
  }
})();
