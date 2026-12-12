---
name: status
description: Summarize OcarinaOs development status and the single most impactful next task.
---
1. Read `docs/roadmap.md` (phases G0, H1–H7, U1–U5) and `CLAUDE.md`.
2. Check `git log --oneline -10` and `git status`, and whether `make` passes.
3. Output a short summary: the current phase, what is done and open in it, any blockers,
   and **one** recommended next task with the files it touches.
