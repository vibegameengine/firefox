(() => {
  let last = null;
  const started = performance.now();
  const tick = () => {
    const shell = document.querySelector("main[lang] h1, main[lang] h2, main[lang] [class*=title]");
    const text = shell ? shell.textContent.trim() : null;
    const canvas = document.querySelector("canvas");
    const state = text ?? (canvas ? "scene" : "none");
    if (state !== last) {
      console.log("stageprobe " + Math.round(performance.now()) + " " + state);
      last = state;
    }
    if (state !== "scene" || performance.now() - started < 600000) {
      setTimeout(tick, 100);
    }
  };
  tick();
})();
