/* VirtualSlop / vslop - page behaviour. Renders the feature list, known
 * issues and roadmap from window.VSLOP_STATUS (docs/status.js). No
 * dependencies. */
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

  /* A badge; its meaning is the plain title tooltip. */
  function badge(key) {
    var d = info(key);
    var b = el("span", "badge t-" + d.tone, d.label);
    if (d.meaning) b.title = d.meaning;
    return b;
  }

  function byId(id) { return doc.getElementById(id); }

  /* ----------------------------------------------------------- renderers */
  function renderUpdated() {
    var nodes = doc.querySelectorAll("[data-updated]");
    for (var i = 0; i < nodes.length; i++) nodes[i].textContent = S.lastUpdated;
    nodes = doc.querySelectorAll("[data-release]");
    for (i = 0; i < nodes.length; i++) nodes[i].textContent = S.release;
  }

  /* The feature list: one table, a heading row per group. */
  function renderFeatures() {
    var box = byId("feature-list");
    if (!box || !S.features) return;
    box.textContent = "";
    var wrap = el("div", "tablewrap");
    var table = el("table", "features");
    var thead = el("thead");
    var hr = el("tr");
    ["Feature", "Since", "Windows", "Linux"].forEach(function (t) { hr.appendChild(el("th", null, t)); });
    thead.appendChild(hr);
    table.appendChild(thead);
    var tb = el("tbody");
    S.features.forEach(function (g) {
      var gr = el("tr", "group");
      var gh = el("th", null, g.group);
      gh.colSpan = 4;
      gh.scope = "colgroup";
      gr.appendChild(gh);
      tb.appendChild(gr);
      g.items.forEach(function (f) {
        var tr = el("tr");
        var td = el("td");
        td.appendChild(el("b", null, f.name));
        if (f.detail) td.appendChild(rich(el("span", "sub"), f.detail));
        tr.appendChild(td);
        tr.appendChild(el("td", "nowrap mono small", f.since || ""));
        [f.win, f.linux].forEach(function (k) {
          var c = el("td", "nowrap");
          c.appendChild(badge(k));
          tr.appendChild(c);
        });
        tb.appendChild(tr);
      });
    });
    table.appendChild(tb);
    wrap.appendChild(table);
    box.appendChild(wrap);
  }

  function renderIssues() {
    var box = byId("known-issues");
    if (!box || !S.issues) return;
    box.textContent = "";
    var ul = el("ul", "issues");
    S.issues.forEach(function (is) {
      var li = el("li");
      li.appendChild(rich(el("b"), is.title));
      if (is.note) li.appendChild(rich(el("p"), is.note));
      ul.appendChild(li);
    });
    box.appendChild(ul);
  }

  function renderRoadmap() {
    var box = byId("roadmap-list");
    if (!box || !S.roadmap) return;
    box.textContent = "";
    var ul = el("ul", "issues roadmap");
    S.roadmap.forEach(function (m) {
      var li = el("li");
      var h = el("div", "ih");
      h.appendChild(el("b", "mono", m.version));
      h.appendChild(el("span", null, m.title));
      li.appendChild(h);
      var items = el("ul");
      m.items.forEach(function (t) { items.appendChild(rich(el("li"), t)); });
      li.appendChild(items);
      ul.appendChild(li);
    });
    box.appendChild(ul);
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
      miss[i].textContent = "The feature list could not be loaded (status.js is missing or has a syntax error).";
    }
    return;
  }
  renderUpdated();
  renderFeatures();
  renderIssues();
  renderRoadmap();
})();
