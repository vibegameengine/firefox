(() => {
  if (!document.getElementById || location.pathname.indexOf("/tests/") !== -1 || location.pathname.indexOf("/resources/") !== -1) return;
  const timer = setInterval(() => {
    const result = document.getElementById("result-number");
    if (!result || !result.textContent) return;
    clearInterval(timer);
    const delta = document.getElementById("confidence-number");
    console.log(`sp3score ${result.textContent} ${delta ? delta.textContent : ""}`);
    const metrics = (globalThis.benchmarkClient && globalThis.benchmarkClient._metrics) || {};
    for (const name of Object.keys(metrics)) {
      if (name.split("/").length <= 2) console.log(`sp3suite ${name} ${metrics[name].mean.toFixed(2)} ${metrics[name].unit}`);
    }
    setTimeout(() => window.close(), 200);
  }, 1000);
})();
