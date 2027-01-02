import {closeSync, constants, fstatSync, openSync, readSync} from 'node:fs';
import {TextDecoder} from 'node:util';

// Match the scalar frontend's byte limit, including a possible UTF-8 BOM.
const maxBytes = 262144;

export function readSource(path) {
  const {O_RDONLY, O_NOFOLLOW, O_NONBLOCK} = constants;
  if (O_NOFOLLOW === undefined || O_NONBLOCK === undefined)
    throw new Error('E_NATIVE_SOURCE_PLATFORM');
  let fd;
  try {
    fd = openSync(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
  } catch {
    throw new Error('E_NATIVE_SOURCE_OPEN');
  }
  try {
    const info = fstatSync(fd);
    if (!info.isFile()) throw new Error('E_NATIVE_SOURCE_TYPE');
    if (info.size > maxBytes) throw new Error('E_NATIVE_SOURCE_SIZE');
    // The file can grow after fstat. Always reserve and read one sentinel byte.
    const bytes = Buffer.alloc(maxBytes + 1);
    let used = 0;
    while (used < bytes.length) {
      const n = readSync(fd, bytes, used, bytes.length - used, null);
      if (n === 0) break;
      used += n;
    }
    if (used > maxBytes) throw new Error('E_NATIVE_SOURCE_SIZE');
    try {
      return new TextDecoder('utf-8', {fatal:true}).decode(bytes.subarray(0, used));
    } catch {
      throw new Error('E_NATIVE_SOURCE_UTF8');
    }
  } finally {
    closeSync(fd);
  }
}
