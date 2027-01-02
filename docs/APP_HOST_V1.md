# An Atto process inside an app

`src/main/cpp/oreslang/runtime/AttoAppHostV1.h` starts and stops an Atto process
inside another program, such as a phone or desktop app. The app has its own `main`.
The guest is an ordinary Atto program: its `main` runs, and it may have any number of
actors.

```sh
ATTO_APP_HOST=1 scripts/build-native-source-cli.sh guest.o out   # makes out/libatto-app.a
```

The app links that library with the C++ library, and with SQLite if the guest uses it.

- **Messages.** The guest reads lines with `readch stdio.in` and answers with
  `stdio.println`. Those are private channels to the app, not its standard streams. The
  app can watch them in the loop of its main thread, and writing never waits. What the
  lines mean is up to the app and the guest.
- **Signals and exit belong to the app.** The runtime changes no signal handler, blocks
  signals only on its own threads, and never ends the app's process. The exception is a
  broken rule of the runtime itself, which aborts as in any Atto program.
- **Stopping.** `atto_app_stop_v1` does what SIGTERM does to an Atto program: cleanup
  runs, for at most 5 seconds. Closing the input is the gentler way, if the guest's
  `main` returns then. Code that calculates without end and never waits can't be stopped:
  `atto_app_wait_v1` keeps returning 0, and no other Atto process can start until the app
  itself ends. An ordinary program is the same, but there the system can kill it.
- **Files.** Start with `--folder PATH` first, and then for example `--allow-read=.` and
  `--allow-write=.`, to give the guest a folder of the app, such as its data folder. Paths
  are beneath it, and the guest reaches nothing outside it. Without `--folder` they are
  beneath the working folder of the app.
- **One at a time.** Another process can start after the last one was closed.
- **No door for an operator.** An app can't be combined with actor hot upgrade, saved
  actors or chosen schedules.

Limits: macOS, Linux, iOS and Android (from version 7, 64-bit). Not Windows. iOS was
tested in the iPhone simulator with the to-do app of AttoXP, and Android in its emulator;
neither was tested on a physical phone. A native thread of the guest must end by itself
before the process can. On macOS, the system keeps some memory of an ended process for
reuse: about 90 MB in a small test, which did not grow over 1,000 starts.

`tests/app_host_v1.mjs` checks this on macOS and Linux. With `--android` it also compiles
and links for Android, but does not run there.
