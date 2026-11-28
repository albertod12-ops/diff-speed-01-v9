// Entry driver for the diff-speed bout: read the cases, answer each one
// with the solver in this repository, write the answers out.
//
// The harness runs `node main.ts` (node22) with the cases at /input and
// expects the answers at /output; outside a container the two directories
// come from MAKEFUN_INPUT_DIR and MAKEFUN_OUTPUT_DIR instead. V8's
// incremental marking is switched off before the solver loads, the same
// tuning the house baseline runs under, so the timed work is measured
// on the same footing.
//
// The solver is a native N-API addon (solve.node, loaded by solve.js):
// runAllFile lets it mmap the input and write the output itself, so no
// bytes cross the JS boundary. If the addon cannot load, solve.js
// answers in JS instead (same answers, slower), so no input is ever
// refused for its shape. This driver only writes answers.json; it
// never removes the output directory (or anything in it) — the
// turkey-v4.3 failure class (rmSync of a bind-mounted /output) cannot
// happen here.

import { join } from 'node:path';
import { setFlagsFromString } from 'node:v8';

setFlagsFromString('--no-incremental-marking');

const { runAllFile } = await import(new URL('./solve.js', import.meta.url).href);

const inDir = process.env.MAKEFUN_INPUT_DIR ?? '/input';
const outDir = process.env.MAKEFUN_OUTPUT_DIR ?? '/output';

runAllFile(join(inDir, 'cases.json'), join(outDir, 'answers.json'));
