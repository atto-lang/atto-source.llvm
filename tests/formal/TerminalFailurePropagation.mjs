// Proposed hosted synchronous failure ABI reference, NOT compiler execution.
// Each frame owns 0..2 distinct resources. A fault is injected before the
// child call or after the child has returned. Check order and identities,
// not only total drop counts. No actor, defer, or recover semantics assumed.
import assert from 'node:assert/strict';

function expected(owners, fault) {
  const events = [];
  function visit(i) {
    events.push(`enter:${i}`);
    for (let j = 0; j < owners[i]; j++) events.push(`acquire:${i}:${j}`);
    let failed = fault?.depth === i && fault.when === 'before';
    if (failed) events.push(`failure:${i}:before`);
    if (!failed && i + 1 < owners.length) {
      events.push(`call:${i}`);
      failed = visit(i + 1);
    }
    if (!failed && fault?.depth === i && fault.when === 'after') {
      events.push(`failure:${i}:after`);
      failed = true;
    }
    if (!failed) events.push(`continue:${i}`);
    for (let j = owners[i] - 1; j >= 0; j--) events.push(`drop:${i}:${j}`);
    events.push(`${failed ? 'propagate' : 'return'}:${i}`);
    return failed;
  }
  const failed = visit(0);
  if (failed) events.push(`diagnostic:${fault.depth}:${fault.when}`);
  events.push('region:end', failed ? 'status:failure' : 'status:success');
  return events;
}

function machine(owners, fault, mutant = '') {
  const events = [], stack = [];
  let pending = null, earlyClose = false;
  function push(depth) {
    events.push(`enter:${depth}`);
    const live = Array.from({ length: owners[depth] }, (_, j) => {
      const id = `${depth}:${j}`;
      events.push(`acquire:${id}`);
      return id;
    });
    stack.push({ depth, live, pc: 'before' });
  }
  push(0);
  while (stack.length) {
    const frame = stack.at(-1);
    const i = frame.depth;
    if (frame.pc === 'before' || frame.pc === 'after') {
      if (!pending && fault?.depth === i && fault.when === frame.pc) {
        pending = `${i}:${frame.pc}`;
        events.push(`failure:${pending}`);
        if (mutant === 'earlyRegionEnd') {
          events.push('region:end'); earlyClose = true;
        }
      }
      if (pending) frame.pc = 'cleanup';
      else if (frame.pc === 'before' && i + 1 < owners.length) {
        events.push(`call:${i}`);
        frame.pc = 'after'; push(i + 1);
      } else if (frame.pc === 'before') frame.pc = 'after';
      else { events.push(`continue:${i}`); frame.pc = 'cleanup'; }
      continue;
    }
    if (mutant === 'resumeCaller' && pending && i === 0)
      events.push(`continue:${i}`);
    const ids = mutant === 'fifoDrop' ? frame.live : [...frame.live].reverse();
    for (const id of ids) events.push(`drop:${id}`);
    if (mutant === 'doubleDrop' && pending && ids.length) events.push(`drop:${ids[0]}`);
    events.push(`${pending ? 'propagate' : 'return'}:${i}`);
    stack.pop();
    if (mutant === 'swallowFailure' && stack.length) pending = null;
    if (mutant === 'rewriteDiagnostic' && pending && stack.length) pending = `${i}:rewritten`;
  }
  if (pending) events.push(`diagnostic:${pending}`);
  if (!earlyClose) events.push('region:end');
  events.push(pending && mutant !== 'publishSuccess' ? 'status:failure' : 'status:success');
  return events;
}

const mutants = Object.fromEntries(['resumeCaller', 'fifoDrop', 'doubleDrop',
  'swallowFailure', 'rewriteDiagnostic', 'earlyRegionEnd', 'publishSuccess'].map(k => [k, 0]));
let cases = 0, failures = 0, events = 0;
for (let depth = 1; depth <= 4; depth++) {
  for (let word = 0; word < 3 ** depth; word++) {
    const owners = Array.from({ length: depth }, (_, i) => Math.floor(word / 3 ** i) % 3);
    const faults = [null];
    for (let i = 0; i < depth; i++) for (const when of ['before', 'after']) faults.push({ depth: i, when });
    for (const fault of faults) {
      const reference = expected(owners, fault);
      assert.deepEqual(machine(owners, fault), reference, JSON.stringify({ owners, fault }));
      const terminal = reference.at(-1);
      assert.equal(terminal, fault ? 'status:failure' : 'status:success');
      const acquired = reference.filter(x => x.startsWith('acquire:')).map(x => x.slice(8)).sort();
      const dropped = reference.filter(x => x.startsWith('drop:')).map(x => x.slice(5)).sort();
      assert.deepEqual(dropped, acquired);
      for (const mutant of Object.keys(mutants)) {
        if (JSON.stringify(machine(owners, fault, mutant)) !== JSON.stringify(reference)) mutants[mutant]++;
      }
      cases++; failures += Number(fault !== null); events += reference.length;
    }
  }
}
assert.equal(cases, 972);
assert.equal(failures, 852);
assert.ok(Object.values(mutants).every(n => n > 0));
console.log('TERMINAL_FAILURE_REFERENCE_PASS ' + JSON.stringify({ cases, failures, events, mutants }));
