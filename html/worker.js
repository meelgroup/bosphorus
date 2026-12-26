// One worker per run: Bosphorus keeps global state, and Stop is terminate().
importScripts("bosphorus.js");

let lines = [];
let lastFlush = 0;

function flush() {
    if (lines.length) postMessage({ type: "log", text: lines.join("\n") + "\n" });
    lines = [];
    lastFlush = performance.now();
}

function print(line) {
    lines.push(line);
    if (performance.now() - lastFlush > 60) flush();
}

const ready = createBosphorus({ print, printErr: print });
ready.then(
    () => postMessage({ type: "ready" }),
    (e) => postMessage({ type: "failed", text: String(e) }));

onmessage = async ({ data }) => {
    const m = await ready;
    const read = (f) => (m.FS.analyzePath(f).exists ? m.FS.readFile(f, { encoding: "utf8" }) : "");
    m.FS.writeFile(data.file, data.input);
    let code = -1;
    try {
        code = m.callMain(data.args);
    } catch (e) {
        print("ERROR: " + e);
    }
    flush();
    postMessage({ type: "done", code, anf: read("/out.anf"), cnf: read("/out.cnf") });
};
