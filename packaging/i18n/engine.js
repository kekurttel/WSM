  const supported = new Set(LANGS.map(([code]) => code));
  // English text (spaces around it ignored) -> its translation, per language, made when first used.
  const maps = {};
  const tableOf = (loc) => {
    if (!maps[loc]) {
      const m = new Map();
      KEYS.forEach((k, i) => m.set(k.trim(), TABLES[loc][i].trim()));
      maps[loc] = m;
    }
    return maps[loc];
  };
  let locale = "en";
  // The host the pages run on. WSM's window shows the pages of its own PC, so the browser's word
  // is right from the first text on; wsmd's status confirms it (wsmPlatform below).
  let onLinux = /^Linux/.test(navigator.platform || "");
  // What a Linux host says instead of a text that names Windows: [text, already translated].
  const forLinux = (body) => {
    const own = LINUX_TEXTS.get(body.replace(/\s+/g, " "));
    if (own) return own[locale] ? [own[locale], true] : [own.en, false];
    for (const [pattern, replacement] of LINUX_PATTERNS)
      if (pattern.test(body)) return [body.replace(pattern, replacement), false];
    return [body, false];
  };
  const translate = (value) => {
    if (!onLinux && (locale === "en" || !TABLES[locale])) return value;
    const leading = value.match(/^\s*/)[0];
    let body = value.trim(), done = false;
    const trailing = body ? value.match(/\s*$/)[0] : "";
    if (!body) return value;
    if (onLinux) [body, done] = forLinux(body);
    if (done || locale === "en" || !TABLES[locale]) return leading + body + trailing;
    const m = tableOf(locale);
    if (m.has(body)) return leading + m.get(body) + trailing;
    for (let i = 0; i < PATTERNS.length; i++)
      if (PATTERNS[i].test(body)) return leading + body.replace(PATTERNS[i], DYNAMIC[locale][i]) + trailing;
    return leading + body + trailing;
  };

  const textSource = new WeakMap();
  const textRendered = new WeakMap();
  const attrSource = new WeakMap();
  const attrRendered = new WeakMap();

  function localizeText(node) {
    if (node.nodeType !== Node.TEXT_NODE || !node.parentElement) return;
    if (node.parentElement.closest(".i18n-language, script, style")) return;   // language names stay
    const current = node.nodeValue;
    if (!textSource.has(node) || textRendered.get(node) !== current) textSource.set(node, current);
    const value = translate(textSource.get(node));
    textRendered.set(node, value);
    if (node.nodeValue !== value) node.nodeValue = value;
  }

  function localizeElement(el) {
    if (!(el instanceof Element)) return;
    for (const attr of ["title", "aria-label", "placeholder"]) {
      if (!el.hasAttribute(attr)) continue;
      const current = el.getAttribute(attr);
      let values = attrSource.get(el);
      if (!values) { values = {}; attrSource.set(el, values); }
      let rendered = attrRendered.get(el);
      if (!rendered) { rendered = {}; attrRendered.set(el, rendered); }
      if (!Object.prototype.hasOwnProperty.call(values, attr) || rendered[attr] !== current) values[attr] = current;
      const value = translate(values[attr]);
      rendered[attr] = value;
      if (value !== current) el.setAttribute(attr, value);
    }
  }

  function walk(root) {
    if (root.nodeType === Node.TEXT_NODE) { localizeText(root); return; }
    if (!(root instanceof Element)) return;
    localizeElement(root);
    const walker = document.createTreeWalker(root, NodeFilter.SHOW_TEXT);
    let node;
    while ((node = walker.nextNode())) localizeText(node);
    root.querySelectorAll("*").forEach(localizeElement);
  }

  // Every language picker lists the languages in their own names.
  function fillPickers() {
    document.querySelectorAll("select.i18n-language").forEach((select) => {
      if (select.options.length !== LANGS.length) {
        select.textContent = "";
        for (const [code, name] of LANGS) select.add(new Option(name, code));
      }
      select.value = locale;
    });
  }

  function setLocale(value) {
    locale = supported.has(value) ? value : "en";
    document.documentElement.lang = locale;
    try { localStorage.setItem("wsm.locale", locale); } catch {}
    fillPickers();
    if (document.body) walk(document.body);
  }

  // The saved choice, else the desktop's display languages in order: exact (pt-BR), then by language
  // (de-AT -> de, zh-TW -> zh-CN, pt-PT -> pt-BR), else English.
  const selectLocale = () => {
    let saved = "";
    try { saved = localStorage.getItem("wsm.locale") || ""; } catch {}
    if (supported.has(saved)) return saved;
    const wanted = (navigator.languages && navigator.languages.length ? navigator.languages : [navigator.language || "en"]);
    for (const tag of wanted) {
      const exact = LANGS.find(([code]) => code.toLowerCase() === String(tag).toLowerCase());
      if (exact) return exact[0];
      const base = String(tag).toLowerCase().split("-")[0];
      const same = LANGS.find(([code]) => code.toLowerCase().split("-")[0] === base);
      if (same) return same[0];
    }
    return "en";
  };

  // The pages call this with the "platform" of wsmd's status; nothing changes when it's missing.
  window.wsmPlatform = (name) => {
    if (!name || (name === "linux") === onLinux) return;
    onLinux = name === "linux";
    if (document.body) walk(document.body);
  };

  document.addEventListener("change", (event) => {
    if (event.target.matches?.(".i18n-language")) setLocale(event.target.value);
  });
  const observer = new MutationObserver((records) => {
    for (const record of records) {
      if (record.type === "characterData") localizeText(record.target);
      else for (const node of record.addedNodes) walk(node);
    }
  });
  observer.observe(document.documentElement, { subtree: true, childList: true, characterData: true });
  setLocale(selectLocale());
