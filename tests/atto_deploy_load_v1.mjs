#!/usr/bin/env node
// How long HTTP requests take while atto-deploy changes the actors that answer them.
//
//   node tests/atto_deploy_load_v1.mjs --deploy PATH --compiler PATH [--emit MODE]
//        [--rate 2000] [--cycles 40] [--actors 16] [--carriers 4]
//
// A server answers requests at a fixed rate. Every cycle deploys another new version with the
// same state: stage, half of the actors, all of them, promote. Each step has 250 ms or more.
// `inspect` changes nothing, so its row shows what it costs to start a command beside the
// server. The script fails if a request fails, an actor loses a count or an old version answers
// after the switch.
import assert from 'node:assert/strict';
import { execFile, execFileSync, spawn } from 'node:child_process';
import { chmodSync, mkdtempSync, readFileSync, rmSync } from 'node:fs';
import { connect } from 'node:net';
import { cpus, platform } from 'node:os';
import { join, resolve } from 'node:path';
import { Worker, isMainThread, parentPort, workerData } from 'node:worker_threads';

const now = () => Number(process.hrtime.bigint()) / 1e6; // one clock for both threads
const STEP = 250, WINDOW = 200;

// Sends requests at the given rate, whether or not earlier ones were answered.
function load({ port, rate, connections }) {
  const idle = [], queue = [], results = [];
  let stopped = false, sent = 0, open = 0;
  const first = now();
  const serve = () => {
    while (queue.length && idle.length) {
      const socket = idle.shift(); // in turn: the server closes one that waits for 5 seconds
      socket.began = queue.shift();
      socket.idle = socket.began - socket.rests;
      socket.write('GET / HTTP/1.1\r\nHost: load\r\n\r\n');
    }
    if (stopped && !queue.length && idle.length === open) {
      for (const socket of idle) socket.destroy();
      parentPort.postMessage(results);
      parentPort.close();
    }
  };
  const start = () => {
    const socket = connect({ port, host: '127.0.0.1', noDelay: true });
    let text = '';
    ++open;
    socket.setEncoding('latin1');
    const rest = () => { socket.rests = now(); idle.push(socket); serve(); };
    socket.on('connect', rest);
    socket.on('data', (more) => {
      text += more;
      const head = text.indexOf('\r\n\r\n');
      const length = head < 0 ? undefined : /\r\ncontent-length: *(\d+)/i.exec(text.slice(0, head));
      if (!length || text.length < head + 4 + Number(length[1])) return;
      results.push([socket.began, now(), text.slice(9, 12), text.slice(head + 4)]);
      socket.began = undefined;
      text = '';
      rest();
    });
    socket.on('error', () => {});
    socket.on('close', () => {
      if (stopped && !queue.length && socket.began === undefined) return;
      --open;
      if (socket.began !== undefined) results.push([socket.began, now(), 'closed', `${text} after ${socket.idle} ms without a request`]);
      const at = idle.indexOf(socket);
      if (at >= 0) idle.splice(at, 1);
      start();
    });
  };
  for (let i = 0; i < connections; ++i) start();
  const tick = setInterval(() => {
    for (const due = (now() - first) * rate / 1000; sent < due; ++sent) queue.push(now());
    serve();
  }, 1);
  parentPort.on('message', () => { stopped = true; clearInterval(tick); serve(); });
}

async function measure() {
  const { change, image, option, root, server, work } = await import('./general_actor_harness_v1.mjs');
  const [rate, cycles, actors, carriers] = [['rate', 2000], ['cycles', 40], ['actors', 16], ['carriers', 4]].map(([name, value]) => Number(option(name, value)));
  const client = resolve(option('deploy'));
  const v1 = change(readFileSync(join(root, 'tests/fixtures/http_actor_upgrade_v1.atto'), 'utf8'), ['.pooled(1)', `.pooled(${actors})`]);
  assert(cycles < 63, 'a server takes at most 62 images'); // and keeps them all
  const binary = await server('server', v1), images = [], names = Array.from({ length: cycles }, (_, at) => `v${at + 2}`);
  await Promise.all(Array.from({ length: 4 }, async () => {
    for (let name; (name = names.shift());) images[name.slice(1) - 2] = await image(name, change(v1, ['"v1 ', `"${name} `]));
  }));

  const directory = mkdtempSync('/tmp/atto-load.'), socket = join(directory, 'ctl');
  chmodSync(directory, 0o700);
  const child = spawn(binary, ['0', '256', String(carriers), `--actor-control-socket=${socket}`], { stdio: ['ignore', 'pipe', 'inherit'] });
  const ended = new Promise((done) => child.on('close', (code, signal) => done(code ?? signal)));
  const port = await new Promise((done, failed) => {
    child.stdout.setEncoding('utf8').once('data', (text) => done(Number(text.trim())));
    ended.then((code) => failed(new Error(`the server ended with ${code}`)));
  });
  const memory = () => Number(execFileSync('ps', ['-o', 'rss=', '-p', child.pid], { encoding: 'utf8' })) / 1024;
  const sleep = (ms) => new Promise((done) => setTimeout(done, ms));
  const steps = [];
  const deploy = async (verb, ...args) => {
    const began = now();
    const output = await new Promise((done, failed) => execFile(client, [verb, '--socket', socket, ...args], { encoding: 'utf8' },
      (error, stdout, stderr) => error ? failed(new Error(`${verb} ${args.join(' ')}\n${stdout}${stderr}`)) : done(stdout)));
    const name = verb === 'traffic' ? `traffic ${args.at(-1)}%` : verb;
    steps.push({ name, began, took: now() - began });
    await sleep(Math.max(50, STEP - (now() - began)));
    return output;
  };

  const generator = new Worker(new URL(import.meta.url), { workerData: { port, rate, connections: 32 } });
  const answers = new Promise((done, failed) => generator.on('message', done).on('error', failed));
  await sleep(2000); // warm up
  const cohort = ['--cohort', 'Counter'], switches = [];
  let one, two;
  const first = now();
  assert.match(await deploy('inspect'), new RegExp(`\nmembers\t${actors}\n`));
  for (let cycle = 0; cycle < cycles; ++cycle) {
    const next = images[cycle];
    await sleep(STEP);
    one ??= memory();
    assert.match(await deploy('inspect'), /\ncandidate\tnone\n/);
    const began = now();
    await deploy('stage', ...cohort, '--image', next.path, '--sha256', next.sha256);
    two ??= memory();
    await deploy('traffic', ...cohort, '--percent', '50');
    await deploy('traffic', ...cohort, '--percent', '100');
    switches.push({ version: `v${cycle + 2} `, began, done: now() });
    await deploy('promote', ...cohort);
  }
  const last = now(), memoryAtEnd = memory();
  generator.postMessage('stop');
  const results = await answers;
  child.kill('SIGTERM');
  await ended;
  rmSync(directory, { recursive: true });
  rmSync(work, { recursive: true });

  // No request failed, and each actor counted every one of its own exactly once.
  const bad = results.filter(([, , status, body]) => status !== '200' || !/^v\d+ kept \d+$/.test(body));
  assert.deepEqual(bad.slice(0, 5), [], `${bad.length} requests failed`);
  const counts = new Map();
  for (const [, , , body] of results) { const n = Number(body.split(' ')[2]); counts.set(n, (counts.get(n) ?? 0) + 1); }
  assert(counts.get(1) <= actors, 'an actor began again');
  for (let n = 2; n <= counts.size; ++n) assert(counts.get(n) <= counts.get(n - 1), `count ${n} came more often than ${n - 1}`);
  // Until the next stage, only the version that was switched to answers.
  switches.forEach(({ version, done }, at) => {
    const until = switches[at + 1]?.began ?? Infinity;
    for (const [sent, got, , body] of results) assert(sent < done || got >= until || body.startsWith(version), `${body} after the switch to ${version}`);
  });

  const at = (sorted, part) => sorted[Math.min(sorted.length - 1, Math.floor(sorted.length * part))];
  const sorted = (values) => values.sort((a, b) => a - b), median = (values) => at(sorted([...values]), 0.5);
  const ms = (value) => value.toFixed(2).padStart(9);
  results.sort((a, b) => a[0] - b[0]);
  const rows = new Map();
  let next = 0;
  for (const { name, began, took } of steps.slice(1)) {
    const until = began + Math.max(WINDOW, took + 20);
    while (results[next]?.[0] < began) ++next;
    const waits = [];
    for (let i = next; results[i]?.[0] < until; ++i) waits.push(results[i][1] - results[i][0]);
    const row = rows.get(name) ?? { waits: [], slowest: [], took: [] };
    rows.set(name, { waits: row.waits.concat(waits), slowest: [...row.slowest, Math.max(...waits)], took: [...row.took, took] });
  }
  const measured = results.filter(([sent]) => sent >= first && sent < last).length;
  console.log(`${platform()} ${cpus()[0].model}, ${cpus().length} processors; ${actors} actors, ${carriers} carriers, ${cycles} deployments, ${Math.round(measured / (last - first) * 1000)} requests per second, ${results.length} in all, none failed`);
  console.log('milliseconds   requests   median      99%    99.9%  slowest  slowest of a middling step  command');
  for (const [name, { waits, slowest, took }] of rows) {
    sorted(waits);
    console.log(name.padEnd(13), String(waits.length).padStart(9), ms(at(waits, 0.5)), ms(at(waits, 0.99)), ms(at(waits, 0.999)), ms(waits.at(-1)), ms(median(slowest)).padStart(27), ms(median(took)));
  }
  console.log(`memory: ${one.toFixed(1)} MiB before the first deployment, ${two.toFixed(1)} MiB with the first new version beside the old one, ${memoryAtEnd.toFixed(1)} MiB after ${cycles} versions, which all stay loaded`);
}

if (isMainThread) await measure();
else load(workerData);
