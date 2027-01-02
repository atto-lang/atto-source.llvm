// Cuts the power of a virtual disk while actors write to it. Needs root on Linux.
//   ATTO_LLVM=path/to/atto-llvm node tests/event_sourced_service_v1_power_cut.mjs [CUTS]
//
// A killed process keeps what the kernel has buffered. Here the disk starts to fail
// every request at a random moment, and the file system is unmounted before the disk
// comes back, so everything that was only buffered is lost. A disk that lies about
// flushing its own cache is not simulated.
import {execFileSync} from 'node:child_process';
import {mkdirSync, mkdtempSync, rmSync, writeFileSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {setTimeout as sleep} from 'node:timers/promises';
import {Accounts, build} from './event_sourced_service_v1_driver.mjs';

const cuts = Number(process.argv[2] ?? 20);
const sh = (command, ...args) => execFileSync(command, args, {encoding: 'utf8'}).trim();
const attempt = (...command) => { try { sh(...command); } catch { /* Already gone. */ } };
const work = mkdtempSync(join(tmpdir(), 'atto-power-')), name = `atto-power-${process.pid}`;
const image = join(work, 'disk.img'), mount = join(work, 'mount'), device = `/dev/mapper/${name}`;
const host = await build(work, '');
mkdirSync(mount);
writeFileSync(image, '');
sh('truncate', '-s', '256M', image);
const loop = sh('losetup', '--find', '--show', image), sectors = sh('blockdev', '--getsz', loop);

// Later requests succeed, or all fail. Nothing is flushed.
function disk(on) {
  sh('dmsetup', 'suspend', '--noflush', '--nolockfs', name);
  sh('dmsetup', 'load', name, '--table', on ? `0 ${sectors} linear ${loop} 0` : `0 ${sectors} error`);
  sh('dmsetup', 'resume', name);
}
try {
  sh('dmsetup', 'create', name, '--table', `0 ${sectors} linear ${loop} 0`);
  sh('mkfs.ext4', '-q', device);
  sh('mount', device, mount);
  let accounts, acknowledged = 0, stored_only = 0, effects = 0;
  for (let cut = 0; cut < cuts; cut++) {
    // Four cuts for each database, so creating the files is tested too.
    if (cut % 4 === 0) accounts = new Accounts(host, join(mount, `bank-${cut}.db`), 8);
    const before = [accounts.acknowledged, accounts.stored_only];
    await accounts.round(async child => {
      disk(false);
      await sleep(Math.random() * 30); // The actors notice that the disk is gone.
      child.kill('SIGKILL');
    });
    sh('umount', mount);
    disk(true);
    sh('mount', device, mount);
    acknowledged += accounts.acknowledged - before[0];
    stored_only += accounts.stored_only - before[1];
    if (cut % 4 === 3) {
      await accounts.check_file();
      effects += accounts.effects;
    }
  }
  console.log(`${cuts} power cuts, ${acknowledged} acknowledged commands, ${stored_only} stored without a reply, ${effects} effects: nothing lost or repeated`);
} catch (error) {
  console.error(error); // Before the cleanup, which can fail too.
  process.exitCode = 1;
} finally {
  attempt('umount', mount);
  attempt('dmsetup', 'remove', '--retry', name);
  attempt('losetup', '-d', loop);
  rmSync(work, {recursive: true, force: true});
}
