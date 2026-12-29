# Crash reports

When NHL 27 crashes, Faceoff can send a report for you, so you do not have to find and send a log. The report goes to the team
that runs the online server (Faceoff's **Multiplayer** tab shows who that is).

This is off until you say yes. Faceoff asks once, and the **Send crash reports** switch on the Play tab changes your answer at
any time, from the next start of the game. A Windows notification tells you that a report was sent. Without a connection the
report is kept on your PC and sent at the next start of the game.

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
| `last_report.json` | Exactly what was sent last |
| `history.txt` | One line per report, with its number. Tell us the number if you ask about a crash |
| `pending.json` | A report that could not be sent. The next start of the game tries again |

## For developers

The code is `src/common/crashReport.cpp`. The emulator starts itself a second time as a small watcher that waits for the game to
end, because many crashes end a process without running any more of its code.

- Nothing is sent, and the watcher does not start, unless `KYTY_CRASH_REPORTS=1` is set. Faceoff sets it when the switch is on.
- Another address for tests (`https`, or `http` on this PC): see the top of `tests/CrashReportTests.cpp`.
- `crash_report_tests` checks the rules. `crash_report_tests read` and its other modes end a process in each way, to test the
  whole path against a local website.
