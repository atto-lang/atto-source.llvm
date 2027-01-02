// Test-only adapter for the native scalar ABI. Do not alter the guest body.
export function observeNativeIR(ir) {
  const count=(s)=>ir.split(s).length-1;
  if(typeof ir!=='string'||count('define i32 @main()')!==1||count('@main')!==1||
    count('define i64 @__oreslang_guest_main()')!==1||
    !/call i64 @__oreslang_guest_main\(\)/.test(ir)||ir.includes('@__atto_observed_os_wrapper'))
    throw Error('unexpected native scalar entry ABI');
  return ir.replace('define i32 @main()','define i32 @__atto_observed_os_wrapper()');
}
export const observerC='#include <stdint.h>\n#include <inttypes.h>\n#include <stdio.h>\nextern int64_t __oreslang_guest_main(void);\nint main(void){ return printf("%" PRId64 "\\n", __oreslang_guest_main()) < 0 ? 2 : 0; }\n';
