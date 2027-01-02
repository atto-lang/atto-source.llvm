// Closed scalar guest profile. The frontend path is trusted build configuration.
import {readSource} from './read-source.mjs';
import {pathToFileURL} from 'node:url';

if (process.argv.length !== 8) throw new Error('E_NATIVE_ARGUMENTS');
const [frontend, file, profile, pkg, symbol, digest] = process.argv.slice(2);
if (profile !== 'regular') throw new Error('E_NATIVE_DENIED');
if (!/^[0-9a-f]{64}$/.test(digest ?? '')) throw new Error('E_NATIVE_DIGEST');
const source = readSource(file);
const {lowerNativeMain} = await import(pathToFileURL(frontend));
const call = lowerNativeMain(source,{profile,package:pkg,symbol,signature:'i64,i64->i64'});
if (call.package !== pkg || call.symbol !== symbol || call.signature !== 'i64,i64->i64' ||
    ![pkg,symbol].every(s => /^[a-z_][a-z_0-9]{0,62}$/.test(s)) ||
    ![call.a,call.b].every(n => typeof n === 'bigint' && BigInt.asIntN(64,n) === n))
  throw new Error('E_NATIVE_IR');
const constant = (name,value) =>
  '@'+name+' = private constant ['+(value.length+1)+' x i8] c"'+value+'\\00"';
console.log([
  constant('pkg',pkg),constant('symbol',symbol),constant('digest',digest),
  'declare i32 @atto_native_launch(i32, ptr, ptr, ptr, ptr, i64, i64)',
  'define i32 @main(i32 %argc, ptr %argv) {',
  '  %status = call i32 @atto_native_launch(i32 %argc, ptr %argv, ptr @pkg, ptr @symbol, ptr @digest, i64 '+call.a+', i64 '+call.b+')',
  '  ret i32 %status',
  '}'
].join('\n'));
