import {readSource} from './read-source.mjs';
import {pathToFileURL} from 'node:url';
import {dirname,join} from 'node:path';
if (process.argv.length !== 8) throw new Error('E_NATIVE_ARGUMENTS');
const [frontend,manager,helper,store,manifest,digest] = process.argv.slice(2);
if (!/^[0-9a-f]{64}$/.test(digest)) throw new Error('E_NATIVE_DIGEST');
const source = readSource(join(dirname(manifest),'main.atto'));
const host = new URL('./native-host.node.mjs',pathToFileURL(frontend));
const {compileNativeNodeMain} = await import(host);
const guest = compileNativeNodeMain(source,{
  mode:'project',profile:'regular',package:'archive',symbol:'roundtrip_blocking',
  signature:'i64,i64->i64',manager,helper,store,manifest,digest,timeoutMs:15000
});
console.log(String(await guest.main()));
