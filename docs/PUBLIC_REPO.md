# Keeping the public repo clean

This repository is public. Anything pushed here, including commit messages and
pull request text, can be read, copied and indexed by anyone, and stays in the
history even after a later commit deletes it.

## Never commit

- Secrets: tokens, API keys (Steam, Nexus, GitHub), passwords, `.env` files.
- Signing certificates and private keys (`.pfx`, `.p12`, `.pem`, `.key`, `.snk`).
  A code-signing key lives in GitHub Actions secrets, never in the tree.
- Personal info: real names beyond the GitHub handle, mail addresses, home
  folder paths such as `C:\Users\<name>`, home network addresses.
- Links back to AI chat sessions or project threads, or session id trailers in
  commit messages.
- Test output: game and mod logs, crash dumps (`.dmp`), report zips,
  `debug-latest.txt`, save games, and player INIs (`Fallout4Prefs.ini`,
  `Fallout4Custom.ini`, `plugins.txt`). Attach those to an issue or share them
  privately instead. The shipped default `dist/WastelandParty.ini` is the one
  INI that is tracked.

## What enforces it

- `.gitignore` keeps logs, dumps, report zips, user INIs, saves, keys and
  certificates out of `git add`.
- CI workflow **Public repo safeguards** runs on every push and pull request:
  - gitleaks scans the whole history for secrets (default rules plus
    `.gitleaks.toml`).
  - `tools/safeguards/check-public.sh` fails on chat links, session or thread
    ids, personal paths or mail in tracked files, new commit messages and the
    pull request title and description, and on file types listed above.
- GitHub secret scanning and push protection are on for the repository, so a
  push with a known token type is refused by GitHub itself.

## Optional local hooks

Run once per clone to get the same checks before each commit:

```
git config core.hooksPath tools/safeguards/hooks
```

`pre-commit` checks the staged files (and runs gitleaks on them when it is on
the PATH; get it from https://github.com/gitleaks/gitleaks/releases).
`commit-msg` checks the message. They run in Git for Windows' bash.

## If something slips through

Deleting it in a new commit is not enough: it stays in the history. Revoke or
rotate any secret first, then rewrite the history (for example with
`git filter-repo`) and force-push, and ask GitHub support to purge cached
views if needed.
