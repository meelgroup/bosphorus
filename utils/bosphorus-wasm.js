#!/usr/bin/env node
// Runs html/bosphorus.wasm like the native binary, e.g. for fuzz.py --bin.
const fs = require("fs");
const path = require("path");
const createBosphorus = require("../html/bosphorus.js");

createBosphorus({
    print: (s) => fs.writeSync(1, s + "\n"),
    printErr: (s) => fs.writeSync(2, s + "\n"),
}).then((m) => {
    const files = process.argv.slice(2).filter((a) => /\.(anf|cnf|gz|txt|sol|map)$/.test(a) || fs.existsSync(a));
    const inside = (f) => path.resolve("/", f);
    for (const f of files) {
        m.FS.mkdirTree(path.dirname(inside(f)));
        if (fs.existsSync(f)) m.FS.writeFile(inside(f), fs.readFileSync(f));
    }
    const ret = m.callMain(process.argv.slice(2));
    for (const f of files) {
        if (m.FS.analyzePath(inside(f)).exists) fs.writeFileSync(f, m.FS.readFile(inside(f)));
    }
    process.exitCode = ret;
});
