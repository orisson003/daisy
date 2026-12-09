# DAISY and malware

DAISY turns any Windows or Linux program into a Mac program. A program from the internet can be malware, and the
rewrite makes it new code that no antivirus signature knows. DAISY therefore boxes in what it builds, in four layers.

## 1. The input is scanned before it is converted
`tools/malscan.py` checks every program, library and archive member DAISY is about to convert against open malware
rules (YARA). A match stops the conversion and DAISY shows a warning: each flagged file, the malware family or kind
the rule names and its description, what a match means (signatures are specific but can now and then match safe
software), and two choices. **Don't Allow** is the default (Return): nothing is converted or changed. **Allow
Anyway** converts it, and a program the check flagged always runs in the sandbox, whatever Full access says, so a
false alarm costs nothing and a real one stays boxed in.

## 2. A download stays a download
The quarantine macOS puts on a downloaded file (`com.apple.quarantine`) is copied onto the app DAISY builds from it.
Gatekeeper and XProtect check the app at its first launch and the user confirms it once, as for any app from the
internet. Without this an app built on the Mac carried no quarantine and was never checked.

## 3. The converted app runs in the App Sandbox
Every converted app is signed with the App Sandbox (`app/convert.sh`, `install_app`):
- its own DAISY folder (`~/Library/Application Support/DAISY/Games/<title>`: its `C:\daisy`, saves, learned files);
- files the user picks in an open or save panel;
- game controllers;
- the network only when the program names a network library or call.

A Windows path such as `C:\Users\...` reaches the real `/Users` in DAISY's 64-bit layer, and the sandbox stops it
there. A game the user marks for full access (a `full-access` file in its DAISY folder) and a game converted from a
Steam library run without the sandbox.

Proved on an Apple-silicon Mac: a probe app without the sandbox writes `~/Documents` and connects out; sandboxed it writes only its
own folder, and connects only with the network entitlement.

## 4. No way out of its own process
DAISY's Windows layers never implement writing into another process, starting a thread in one, loading a driver or
installing a service; the Linux layer has no ptrace, cross-process memory, kernel modules or eBPF. A missing Windows
function answers failure and a Linux system call with no case answers `ENOSYS`. `tools/security_check.py` fails if
one of these is ever added (a stub that only fails is allowed).

## What remains
A converted program can do what any sandboxed app can: use its own files, files the user hands it, and the network
when it has it. Full access removes the sandbox for that game; it is the user's choice, game by game.
