/* VirtualSlop site: light/dark switch. Dark is the default; a choice is
 * kept in this browser (localStorage). Runs in <head> so the page is
 * drawn in the chosen mode from the start. Without scripts the switch is
 * hidden by a <noscript> style in each page. */
(function () {
  var root = document.documentElement, KEY = 'vslop-theme';
  function get() { try { return localStorage.getItem(KEY); } catch (e) { return null; } }
  function apply(t) {
    if (t === 'light') root.setAttribute('data-theme', 'light'); else root.removeAttribute('data-theme');
  }
  apply(get());
  document.addEventListener('DOMContentLoaded', function () {
    var b = document.querySelector('.theme-toggle');
    if (!b) return;
    function label() {
      var light = root.getAttribute('data-theme') === 'light';
      b.textContent = light ? '\u263E' : '\u2600';
      b.setAttribute('aria-label', light ? 'Switch to dark mode' : 'Switch to light mode');
      b.title = b.getAttribute('aria-label');
    }
    label();
    b.addEventListener('click', function () {
      var t = root.getAttribute('data-theme') === 'light' ? 'dark' : 'light';
      apply(t);
      try { localStorage.setItem(KEY, t); } catch (e) {}
      label();
    });
  });
})();
