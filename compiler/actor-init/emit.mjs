import { startup } from './frontend.mjs';
import { emit as replay } from './replay.mjs';

// Specialize each closed site to one actor type. The LLVM guest owns all
// state operations. A bounded reply collector orders results after join.
export function emit(p) {
  if (p.counter && p.isolated) throw Error('E_UNSUPPORTED: isoactor scheduling');
  if (p.counter) return replay(p);
  const actors = [],
    main = [];
  for (const [i, { args }] of p.instances.entries()) {
    const values = [];
    for (const a of args) {
      values[a.slot] = a.value;
      if (a.trace) main.push('stdio.print(' + a.value + ');');
    }
    if (p.guard && values[p.guard.slot] === p.guard.excluded)
      throw Error('E_INIT_FAILURE: statically uninitialized state');
    const expr = startup(
      p,
      (k) => '(' + values[k] + ')',
      (op, a, b) => a + ' ' + op + ' ' + b,
    );
    actors.push(
      'define ' + (p.isolated ? 'isoactor' : 'actor') + ' Child' + i + ' as',
      '  state { let int total = ' + expr + '; }',
      '  receive(ActorMail<int> mail): void {',
      '    stdio.print(self.handle_state(critical-read |s| -> s.total)); return;',
      '  }',
      'end',
    );
    main.push('val ref' + i + ' = spawn Child' + i + '();');
  }
  for (const i of p.instances.keys()) main.push('ref' + i + '.send(0);');
  return [...actors, 'pub fnc main(): int {', ...main, 'return 0;', '}'].join('\n');
}
