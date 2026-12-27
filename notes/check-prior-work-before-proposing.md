---
name: check-prior-work-before-proposing
description: "Before proposing or changing anything in an area, read our own design notes, git log and the tried/ruled-out log; user asked not to go in circles"
metadata:
  node_type: memory
  type: feedback
  originSessionId: 63446a5f-7ab6-451c-bb00-7c6fd48f87bd
  modified: 2026-12-14T21:26:46.406Z
---

Before proposing a fix, an explanation or a test in KytyPS5 (or any long-running project), first check what we
already did and found in that area, and log each hypothesis with its outcome as it is settled.

**Why:** on 2026-12-14 the user caught repeated circles: I proposed "stable split grouping" (already the default
since our own commit bdb591ec), then "round specialization counts" (rejected, then re-found), and spent runs
re-deriving the specialization churn that our own docs/table-calls-design.md already lists as open. The user said:
"can you keep track of what you do and not keep going in circles?"

**How to apply:**
- Before touching an area: read the relevant design note (e.g. docs/table-calls-design.md for table calls/split
  passes), `git log -S <symbol>` / the commits touching the files, and the tried/ruled-out log in
  [[kytyps5-wolverine-split-passes]].
- When a hypothesis is tested, record it there right away: what, how measured, result, and status
  (confirmed / ruled out / open). Check that log before proposing anything that sounds familiar.
- If a proposal matches something already done or ruled out, say so instead of proposing it again.
- Prefer one decisive measurement over a series of guesses; say how confident a claim is and what would verify it.
- Also before ending a report with a "shall I do X next?" question: grep the notes for X's keywords first. On
  2026-12-20 I asked to "measure how many draws repeat unchanged" although the notes already held that measurement
  (FRAME-REPEAT MEASUREMENT 12-19: exact-input memo dead) - my own "not tried yet" line a few lines above it was
  stale. When a note says "not tried yet", check the entries after it before relying on it.
