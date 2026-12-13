// Compares two traces written with $DOLPHIN_TRACE (one "ticks pc hash" line per timeslice, see
// DolphinNoGUI/PlatformHeadless.cpp) and prints where they first differ.
//   node trace-diff.mjs A.txt B.txt
// Output: "same N" if they agree for all N lines both have, otherwise "differ LINE TICKS_BEFORE
// TICKS_A TICKS_B" followed by the lines around it. Exit code 0 when the same, 1 otherwise. A
// difference in the last line of either file doesn't count: a run killed at its time limit leaves
// it cut off.
import fs from 'node:fs';
import readline from 'node:readline';

const [fileA, fileB] = process.argv.slice(2);
const linesOf = (file) => readline.createInterface({ input: fs.createReadStream(file) })[Symbol.asyncIterator]();
const a = linesOf(fileA), b = linesOf(fileB);
const recent = [];
for (let n = 1; ; n++) {
  const [x, y] = await Promise.all([a.next(), b.next()]);
  if (x.done || y.done) {
    console.log(`same ${n - 1}${x.done && y.done ? '' : ` (${x.done ? 'A' : 'B'} ended first)`}`);
    process.exit(0);
  }
  if (x.value !== y.value) {
    const [nx, ny] = await Promise.all([a.next(), b.next()]);
    if (nx.done || ny.done) {
      console.log(`same ${n - 1} (then one of them ends)`);
      process.exit(0);
    }
    const before = recent.length ? recent[recent.length - 1].split(' ')[0] : '0';
    console.log(`differ ${n} ${before} ${x.value.split(' ')[0]} ${y.value.split(' ')[0]}`);
    for (const line of recent) console.log(`  both ${line}`);
    console.log(`  A    ${x.value}`);
    console.log(`  B    ${y.value}`);
    process.exit(1);
  }
  recent.push(x.value);
  if (recent.length > 5) recent.shift();
}
