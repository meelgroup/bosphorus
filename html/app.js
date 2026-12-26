"use strict";

const EXAMPLES = {
    "Small system": `c x0 + x1 + x2 = 0  and  x0*x1 + x1*x2 = 1
x0 + x1 + x2
x0*x1 + x1*x2 + 1
`,
    "Several solutions": `c try the task "List all solutions"
x0*x1 + x2 + 1
x1*x2 + x3
x0 + x3 + x4
`,
    "Unsatisfiable": `x0*x1 + 1
x1*x2 + x0
x2 + x3
x0*x3
`,
    "S-box key recovery": `c The 4-bit PRESENT S-box, y = S(p + k), for two known pairs (p, y):
c S(0 + k) = 0xB and S(5 + k) = 0xA. The key bits are x0 (lowest) to x3.
@SBOX@`,
    "Random quadratic system": null,
};

// The algebraic normal form of each output bit of an S-box (Moebius transform)
function sboxAnf(sbox) {
    return [0, 1, 2, 3].map((bit) => {
        const f = sbox.map((v) => (v >> bit) & 1);
        for (let i = 1; i < 16; i <<= 1)
            for (let j = 0; j < 16; j++) if (j & i) f[j] ^= f[j ^ i];
        return f;
    });
}

function sboxExample() {
    const S = [12, 5, 6, 11, 9, 0, 10, 13, 3, 14, 15, 8, 4, 7, 1, 2];
    const key = 3;
    const out = [];
    [0, 5].forEach((p, n) => {
        const inBit = (i) => 4 + 4 * n + i;
        for (let i = 0; i < 4; i++) out.push(`x${inBit(i)} + x${i}` + ((p >> i) & 1 ? " + 1" : ""));
        sboxAnf(S).forEach((f, bit) => {
            const terms = [];
            f.forEach((on, m) => {
                if (on && m) terms.push([0, 1, 2, 3].filter((i) => (m >> i) & 1).map((i) => "x" + inBit(i)).join("*"));
            });
            if (f[0] ^ ((S[p ^ key] >> bit) & 1)) terms.push("1");
            out.push(terms.join(" + "));
        });
    });
    return out.join("\n") + "\n";
}

// n variables, 2n dense quadratic equations with a planted solution
function mqExample(n) {
    const coin = () => Math.random() < 0.5;
    const sol = Array.from({ length: n }, coin);
    const out = [`c Random quadratic system: ${n} variables, ${2 * n} equations, a planted solution.`];
    for (let e = 0; e < 2 * n; e++) {
        const terms = [];
        let value = false;
        for (let i = 0; i < n; i++) {
            for (let j = i; j < n; j++) {
                if (!coin()) continue;
                terms.push(i === j ? `x${i}` : `x${i}*x${j}`);
                value ^= sol[i] && sol[j];
            }
        }
        if (value) terms.push("1");
        out.push(terms.join(" + "));
    }
    return out.join("\n") + "\n";
}

const $ = (id) => document.getElementById(id);
const tabs = [...document.querySelectorAll("[role=tab]")];
const MAX_SHOWN = 400000;  // characters; Copy and Download always give everything
const MAX_SOLUTIONS = 100;

let result = { solution: "", anf: "", cnf: "", log: "" };
let state = "idle";  // idle, running, done, stopped, failed
let active = "solution";
let worker = null;
let runTimer = null;
let started = 0;

function parseArgs(s) {
    return [...s.matchAll(/"([^"]*)"|'([^']*)'|(\S+)/g)].map((m) => m[1] ?? m[2] ?? m[3]);
}

function parseSolutions(text) {
    return text.split("\n").filter((l) => l.startsWith("v ")).map((l) =>
        l.slice(2).trim().split(/\s+/).filter(Boolean).map((t) =>
            t.startsWith("1+") ? [t.slice(2), 1] : [t, 0]));
}

function note(text) {
    const p = document.createElement("p");
    p.className = "note";
    p.textContent = text;
    return p;
}

function solutionView() {
    const sols = parseSolutions(result.solution);
    if (!sols.length) {
        if (/^s ANF-UNSATISFIABLE/m.test(result.solution)) return [note("The system has no solution.")];
        if (state === "running") return [note("Running… progress is in the Log tab.")];
        if (state === "stopped") return [note("Stopped before a solution was found.")];
        if (state === "failed") return [note("Bosphorus reported an error. See the Log tab.")];
        if (state === "done") return [note("This run did not solve the system. See the other tabs for the ANF and CNF.")];
        return [note("Press Run to solve the system.")];
    }
    const out = [];
    sols.slice(0, MAX_SOLUTIONS).forEach((sol, i) => {
        if (sols.length > 1) out.push(note(`Solution ${i + 1} of ${sols.length}`));
        const dl = document.createElement("dl");
        dl.className = "solution";
        for (const [name, value] of sol) {
            const row = document.createElement("div");
            const dt = document.createElement("dt");
            const dd = document.createElement("dd");
            dt.textContent = dt.title = name;
            dd.textContent = value;
            if (value) dd.className = "one";
            row.append(dt, dd);
            dl.append(row);
        }
        out.push(dl);
    });
    if (sols.length > MAX_SOLUTIONS) {
        out.push(note(`Only the first ${MAX_SOLUTIONS} are shown. Download has all ${sols.length}.`));
    }
    return out;
}

function textView(key) {
    const text = result[key];
    if (text.length > MAX_SHOWN) {
        // the end of a log is the interesting part, the start of a file
        const part = key === "log" ? text.slice(-MAX_SHOWN) : text.slice(0, MAX_SHOWN);
        return [note(`Only the ${key === "log" ? "last" : "first"} ${MAX_SHOWN / 1000} kB are shown. Download has everything.`), part];
    }
    if (text) return [text];
    if (state === "running") return [note(key === "log" ? "Starting…" : "Available when the run finishes.")];
    return [note(state === "idle" ? "Nothing yet. Press Run." : "This run produced no output here.")];
}

function render() {
    const view = $("view");
    const follow = active === "log" && view.scrollTop + view.clientHeight >= view.scrollHeight - 30;
    view.replaceChildren(...(active === "solution" ? solutionView() : textView(active)));
    if (follow) view.scrollTop = view.scrollHeight;
    for (const t of tabs) {
        const on = t.dataset.tab === active;
        t.setAttribute("aria-selected", on);
        t.tabIndex = on ? 0 : -1;
    }
    view.setAttribute("aria-labelledby", "tab-" + active);
    $("copy").disabled = $("download").disabled = !result[active];
}

function show(tab) {
    active = tab;
    render();
    $("view").scrollTop = tab === "log" ? $("view").scrollHeight : 0;
}

function setStatus(text, cls = "") {
    $("status").textContent = text;
    $("status").className = cls;
}

function setBusy(busy) {
    $("run").disabled = busy;
    $("stop").disabled = !busy;
}

const elapsed = () => ((performance.now() - started) / 1000).toFixed(1) + " s";

function finish(newState, status, cls) {
    clearInterval(runTimer);
    state = newState;
    setBusy(false);
    setStatus(status, cls);
    worker.terminate();
    prepareWorker();
    render();
}

function prepareWorker() {
    worker = new Worker("worker.js");
    worker.onmessage = onWorkerMessage;
    worker.onerror = (e) => {
        e.preventDefault();
        fail(e.message || "could not load worker.js");
    };
}

function fail(text) {
    clearInterval(runTimer);
    worker.terminate();
    worker = null;  // Run makes a new one
    result.log += "ERROR: " + text + "\n";
    state = "failed";
    setBusy(false);
    setStatus("Could not run", "bad");
    show("log");
}

function addLog(text) {
    result.log += text;
    result.solution += text.split("\n").filter((l) => /^[sv] /.test(l)).map((l) => l + "\n").join("");
}

let renderQueued = false;
function renderSoon() {
    if (renderQueued) return;
    renderQueued = true;
    setTimeout(() => { renderQueued = false; render(); }, 150);
}

function onWorkerMessage({ data }) {
    if (data.type === "failed") return fail(data.text);
    if (data.type === "log") {
        addLog(data.text);
        renderSoon();
    } else if (data.type === "done") {
        result.anf = data.anf;
        result.cnf = data.cnf;
        const time = elapsed();
        if (data.code !== 0) {
            finish("failed", "Failed after " + time, "bad");
            show("log");
            return;
        }
        const count = parseSolutions(result.solution).length;
        if (count > 1) finish("done", `${count} solutions, ${time}`, "good");
        else if (count === 1) finish("done", `Satisfiable, ${time}`, "good");
        else if (/^s ANF-UNSAT/m.test(result.solution)) finish("done", `Unsatisfiable, ${time}`, "bad");
        else finish("done", `Done, ${time}`, "good");
        if (active === "log" || (active === "solution" && !result.solution)) show(result.solution ? "solution" : "anf");
    }
}

function run() {
    if (state === "running") return;
    const input = $("input").value;
    if (!input.trim()) {
        setStatus("Enter a system first", "bad");
        $("input").focus();
        return;
    }
    const task = $("task").value;
    const isCnf = /^p cnf /m.test(input);
    const file = isCnf ? "/in.cnf" : "/in.anf";
    const args = [file, "--anfwrite", "/out.anf", "--cnfwrite", "/out.cnf", ...parseArgs($("args").value)];
    if (task !== "convert") args.push("--solve");
    if (task === "all") args.push("--allsol");

    result = { solution: "", anf: "", cnf: "", log: "" };
    state = "running";
    started = performance.now();
    setBusy(true);
    setStatus("Running…");
    runTimer = setInterval(() => setStatus("Running, " + elapsed()), 100);
    if (!worker) prepareWorker();
    worker.postMessage({ file, input: input.endsWith("\n") ? input : input + "\n", args });
    render();
}

function pickExample(name) {
    let text = EXAMPLES[name];
    if (text === null) text = mqExample(16);
    $("input").value = text.replace("@SBOX@", sboxExample);
    $("input").scrollTop = 0;
}

for (const name of Object.keys(EXAMPLES)) $("example").add(new Option(name));
$("example").addEventListener("change", (e) => pickExample(e.target.value));

$("run").addEventListener("click", run);
$("stop").addEventListener("click", () => finish("stopped", "Stopped after " + elapsed()));
document.addEventListener("keydown", (e) => {
    if (e.key === "Enter" && (e.ctrlKey || e.metaKey)) {
        e.preventDefault();
        run();
    }
});

tabs.forEach((t, i) => {
    t.addEventListener("click", () => show(t.dataset.tab));
    t.addEventListener("keydown", (e) => {
        const step = { ArrowRight: 1, ArrowLeft: -1 }[e.key];
        if (!step) return;
        const next = tabs[(i + step + tabs.length) % tabs.length];
        show(next.dataset.tab);
        next.focus();
    });
});

$("open").addEventListener("click", () => $("file").click());
$("file").addEventListener("change", async (e) => {
    const f = e.target.files[0];
    if (f) $("input").value = await f.text();
    e.target.value = "";
});

$("copy").addEventListener("click", async () => {
    try {
        await navigator.clipboard.writeText(result[active]);
        $("copy").textContent = "Copied";
    } catch {
        $("copy").textContent = "Copy failed";
    }
    setTimeout(() => { $("copy").textContent = "Copy"; }, 1200);
});

$("download").addEventListener("click", () => {
    const names = { solution: "solution.txt", anf: "simplified.anf", cnf: "system.cnf", log: "bosphorus.log" };
    const a = document.createElement("a");
    a.href = URL.createObjectURL(new Blob([result[active]], { type: "text/plain" }));
    a.download = names[active];
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 1000);
});

pickExample(Object.keys(EXAMPLES)[0]);
prepareWorker();
render();
