# ios-linuxkit 2.7.5 — 2 December 2026

## Changes

- Fixes terminal resizes not reaching programs such as tmux. A process-group
  bookkeeping error meant that a task which left and rejoined its process
  group with `setpgid` was no longer in the group's signal list: window-size
  changes (SIGWINCH) and the keyboard-generated interrupt, stop and quit
  signals sent to the foreground group never reached it, while a direct kill
  still did. Pinch-to-zoom and rotation now resize tmux windows and panes,
  and every program that runs in such a process group.
- The command-line build now forwards host terminal resizes to the guest as
  SIGWINCH; previously the guest console kept its boot-time size.
- Natural drag direction on screens a program owns (from 2.7.4): a swipe up
  scrolls down, like scrolling the terminal's own history.
- Everything in 2.7.3 applies: the startup fix, wheel events, taps and pastes
  reaching programs, tappable links, bracketed paste, mode-aware hardware key
  encoding, focus events and key-name tokens for the extra keys bar. See the
  [2.7.0 release notes](IOS_LINUXKIT_2.7.0.md).

## Compatibility

No guest-side changes other than the signal bookkeeping fix: group signals are
now delivered to every member of a process group, as on Linux. The input
changes from 2.7.0 only affect which bytes the app sends for keys, taps, wheel
events and pastes, following the modes each program requested.

## Known limitations

Same as 2.7.3. Touch-only: no mouse, trackpad or hover support. The Ghostty
frontend keeps legacy key handling without tap routing, wheel events or
bracketed paste. tmux sizes its windows to the most recently active client;
with a second client attached (for example over SSH) a resize on the phone
takes effect once the phone is the active client.
