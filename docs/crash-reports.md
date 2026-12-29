# Automatic crash reports

When NHL 27 crashes, it can send a report to the CrossCrease team at crosscrease.com by itself. You do not have to find and
send a log.

After the first crash a window asks you once. **Yes** sends this report and every later one without asking again. **No**
sends nothing and does not ask again. If you start the game again without answering, the window closes and asks after
the next crash instead.

## What counts as a crash

- The game or the emulator crashed.
- The emulator stopped with an error.
- The picture stood still for 45 seconds or more and you then closed the game.

A normal end, Faceoff's Stop button and the Task Manager do not count.

## What is sent

- The crash details: the kind of crash, where in the program it happened, the registers and the call stack.
- The start and the end of `play_log.txt` (up to 256 KB) and the end of `play_log_errors.txt`.
- The Faceoff version, your Windows (or Wine) version and your graphics card.

These are taken out on your PC first: folder names, your Windows user name, your PC's name, your online ID and sign-in
values, passwords and tokens, e-mail addresses and IP addresses. No memory dump and no save is sent.

The team reads reports to find and fix crashes. They are deleted after 90 days.

## The files

They are in `_CrashReports` in the Faceoff folder:

| File | |
|---|---|
| `choice.txt` | Your answer, `on` or `off`. Change it, or delete the file to be asked again |
| `last_report.json` | Exactly what was sent last |
| `history.txt` | One line per report, with its number. Tell us the number if you ask about a crash |
| `pending.json` | A report that could not be sent, or that waits for your answer. The next start tries again once you said yes |

## For developers

The code is `src/common/crashReport.cpp`. The emulator starts itself a second time as a small watcher that waits for the game to
end, because many crashes end a process without running any more of its code.

- Only builds with a release `tag` in the `build.json` next to `kyty_emulator.exe` ask or send. Your own builds do neither.
- `KYTY_CRASH_REPORTS=0` turns it off and `1` sends without asking, also from your own builds.
- `CROSSCREASE_REPORT_URL` sends to another address (`https`, or `http` on this PC).
- `crash_report_tests` checks the rules. `crash_report_tests read` and its other modes end a process in each way, to test the
  whole path against a local website.
