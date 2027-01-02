import { startup } from './frontend.mjs';

// Replay supervisor input on a single linked worker. Use
// serial turns, keeping every incarnation in a distinct runtime-owned heap.
export function emit(p) {
  const lines = [
    '#include "oreslang/runtime/ActorOwnedI64Heap.h"',
    '#include <array>',
    '#include <iostream>',
    '#include <stdexcept>',
    '#include <memory>',
    'using I = int64_t;',
    'using Inputs = std::array<I,' + p.fields.length + '>;',
    'static I checked(I x, I y, bool sub) { I r; if(sub ? __builtin_sub_overflow(x,y,&r) : __builtin_add_overflow(x,y,&r)) throw std::overflow_error("E_OVERFLOW"); return r; }',
    'struct Heap {',
    '  OresActorI64Heap* h;',
    '  ~Heap(){ if(h){ores_actor_i64_heap_retire(h);if(!ores_actor_i64_heap_try_destroy(h))std::terminate();} }',
    '};',
    'class Actor {',
    '  uint64_t id, generation;',
    '  Heap heap;',
    '  struct Turn { OresActorI64Heap* h; OresActorTurn t; ~Turn(){ores_actor_i64_heap_leave(h,t);} };',
    '  Turn enter(){return {heap.h,ores_actor_i64_heap_enter(heap.h,id,generation)};}',
    'public:',
    '  Actor(const Actor&)=delete;',
    '  Actor(uint64_t key,uint64_t gen,Inputs init):id(key),generation(gen),heap{ores_actor_i64_heap_open(key,gen,1)} {',
    '    if(!heap.h)throw std::bad_alloc();',
    '    auto turn=enter();',
    p.guard
      ? '    if(init[' +
        p.guard.slot +
        ']==' +
        literal(p.guard.excluded) +
        ')throw std::runtime_error("E_INIT_FAILURE");'
      : '',
    '    const I initial=' +
      startup(
        p,
        (i) => 'init[' + i + ']',
        (op, a, b) => 'checked(' + a + ',' + b + ',' + (op === '-') + ')',
      ) +
      ';',
    '    ores_actor_i64_heap_field_init_mutable(heap.h,turn.t.domain,turn.t.epoch,0,initial);',
    '  }',
    '  I receive(I mail) { auto turn=enter(); auto t=turn.t;',
    '    I value=ores_actor_i64_heap_field_read(heap.h,t.domain,t.epoch,0);',
    p.counter
      ? '    if(mail==0)throw std::domain_error("E_DIV_ZERO"); value=checked(value,mail,false); ores_actor_i64_heap_field_write(heap.h,t.domain,t.epoch,0,value);'
      : '    (void)mail;',
    '    return value;',
    '  }',
    '};',
    'int main() try {',
  ];
  function literal(n) {
    return n === '-9223372036854775808' ? 'INT64_MIN' : n + 'LL';
  }
  lines.push('  Inputs s0{};');
  for (const a of p.instances[0].args) lines.push('  s0[' + a.slot + ']=' + literal(a.value) + ';');
  lines.push(
    '  uint64_t generation=1; auto actor=std::make_unique<Actor>(1,generation,s0);',
    '  I mail; while(std::cin>>mail){',
    '    try{std::cout<<actor->receive(mail)<<"\\n";}',
    '    catch(const std::domain_error&){if(generation>=17)throw std::runtime_error("E_RESTART_LIMIT");actor.reset();actor=std::make_unique<Actor>(1,++generation,s0);}',
    '  }',
  );
  lines.push('} catch(const std::exception& e){std::cerr<<e.what();return 1;}');
  return lines.join('\n');
}
