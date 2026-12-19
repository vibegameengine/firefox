const parts = [];
for (let i = 0; i < 50; i++) {
  parts.push(new Function("return " + i + ";")());
}
postMessage(parts.length);
