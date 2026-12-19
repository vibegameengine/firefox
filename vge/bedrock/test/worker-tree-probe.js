(async () => {
  await new Promise((resolve) => setTimeout(resolve, 3000));
  const module = new URL("/@fs/<app>/packages/webgpu-render/src/shared/gi/traceTree/treeBuild.ts", location.href).href;
  const triangles = 75000;
  const rounds = 3;

  const jobSource = `
    import { runTreeJob, triangleBounds, identityOrder } from ${JSON.stringify(module)};
    function positions(count) {
      const out = new Float32Array(count * 9);
      let seed = 1;
      for (let i = 0; i < out.length; i++) {
        seed = (seed * 1103515245 + 12345) >>> 0;
        out[i] = (seed / 4294967296) * 100;
      }
      return out;
    }
    function run(count) {
      const p = positions(count);
      const started = performance.now();
      const bounds = triangleBounds(p, count);
      const result = runTreeJob({ kind: "subtree", depth: 0, leafSize: 8, bounds, order: identityOrder(count) });
      return { ms: performance.now() - started, bytes: result.nodes.byteLength };
    }
    globalThis.treeRun = run;
    if (typeof WorkerGlobalScope !== "undefined" && self instanceof WorkerGlobalScope) {
      self.onmessage = async (event) => {
        if (event.data.nested) {
          const started = performance.now();
          const inner = new Worker(event.data.url, { type: "module" });
          inner.onmessage = (inside) => {
            if (inside.data.ready) {
              inner.postMessage({ count: event.data.count });
              return;
            }
            self.postMessage({ ...inside.data, startup: inside.data.startup, spawn: performance.now() - started });
            inner.terminate();
          };
          return;
        }
        self.postMessage(run(event.data.count));
      };
      self.postMessage({ ready: true, startup: performance.now() });
    }
  `;
  const url = URL.createObjectURL(new Blob([jobSource], { type: "text/javascript" }));
  const results = { main: [], worker: [], nested: [], worker_startup: [] };

  await import(url);
  for (let i = 0; i < rounds; i++) results.main.push(+globalThis.treeRun(triangles).ms.toFixed(0));

  const runWorker = (nested) => new Promise((resolve) => {
    const created = performance.now();
    const worker = new Worker(url, { type: "module" });
    worker.onmessage = (event) => {
      if (event.data.ready) {
        results.worker_startup.push(+(performance.now() - created).toFixed(0));
        worker.postMessage({ count: triangles, nested, url });
        return;
      }
      worker.terminate();
      resolve(event.data);
    };
  });
  for (let i = 0; i < rounds; i++) results.worker.push(+(await runWorker(false)).ms.toFixed(0));
  for (let i = 0; i < rounds; i++) results.nested.push(+(await runWorker(true)).ms.toFixed(0));

  const { triangleBounds, identityOrder } = await import(module);
  const jobUrl = new URL("treeJob.worker.ts", module).href;
  const job = (count) => {
    const p = new Float32Array(count * 9);
    let seed = 7;
    for (let i = 0; i < p.length; i++) {
      seed = (seed * 1103515245 + 12345) >>> 0;
      p[i] = (seed / 4294967296) * 100;
    }
    return { kind: "subtree", depth: 0, leafSize: 8, bounds: triangleBounds(p, count), order: identityOrder(count) };
  };
  const ask = (worker, count) => new Promise((resolve) => {
    const started = performance.now();
    worker.onmessage = () => resolve(performance.now() - started);
    const sent = job(count);
    worker.postMessage(sent, [sent.bounds.buffer, sent.order.buffer]);
  });
  const pool = Math.max(1, navigator.hardwareConcurrency - 2);
  const poolStarted = performance.now();
  const workers = Array.from({ length: pool }, () => new Worker(jobUrl, { type: "module", name: "traceTreeJob" }));
  await Promise.all(workers.map((worker) => ask(worker, 100)));
  results.pool_size = pool;
  results.pool_first_answer_ms = +(performance.now() - poolStarted).toFixed(0);
  const parallelStarted = performance.now();
  const parallel = await Promise.all(workers.slice(0, 4).map((worker) => ask(worker, triangles)));
  results.parallel4_ms = parallel.map((ms) => +ms.toFixed(0));
  results.parallel4_wall_ms = +(performance.now() - parallelStarted).toFixed(0);
  results.again4_ms = (await Promise.all(workers.slice(0, 4).map((worker) => ask(worker, triangles)))).map((ms) => +ms.toFixed(0));
  for (const worker of workers) worker.terminate();
  console.log("treeprobe " + JSON.stringify(results));
})().catch((error) => console.log("treeprobe error " + (error && error.stack || error)));
