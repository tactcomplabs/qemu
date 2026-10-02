# Git hooks

This directory holds git hooks that are tracked in the repo (plain `.git/hooks/` isn't
versioned, so hooks placed there aren't shared automatically).

## Setup

Once per clone, opt into these hooks:

```bash
git config core.hooksPath .githooks
```

## What's here

- `pre-commit` - runs `scripts/checkpatch.pl` against your staged diff and rejects the
  commit if it reports style errors, enforcing QEMU coding style
  (https://www.qemu.org/docs/master/devel/style.html) before code lands, not just at
  review time. Only new/changed lines are checked, not the whole file, so it won't block
  on pre-existing style issues elsewhere in a file you're touching.

  Bypass for a single commit with `git commit --no-verify`.
