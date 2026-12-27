---
name: decide-test-readiness-myself
description: "Decide myself when an emulator run is settled/ready and proceed automatically; don't ask the user to signal it, and don't wait long"
metadata:
  node_type: memory
  type: feedback
  originSessionId: 63446a5f-7ab6-451c-bb00-7c6fd48f87bd
  modified: 2026-12-15T00:50:30.545Z
---

When a test needs the emulator to reach a state (title screen settled, level loaded), detect it myself
and continue automatically; don't ask the user to tell me when it's ready. Keep waits short.

**Why:** 2026-12-15 the user said "I don't want to tell you, do that yourself. But don't wait too long"
after I asked them to signal when the title had settled.

**How to apply:** chain the steps in one background script: wait for the title, then a short quiet-log
window (about 1 minute of no new pipelines/programs) with a hard cap of about 4 minutes, then run the
measurement. Same for menu presses: check the screen and press again myself if a press was lost.
