# Maintainer guide: reviewing contributions and weekly releases

## Branches

- **`main`**: what users install. Only weekly release pull requests are merged here.
- **`develop`**: where contributions land. Contributors open pull requests against it.

Both are protected: changes go through pull requests, CI must pass, and a maintainer (CODEOWNERS) must approve.

## A contribution, step by step

1. A contributor opens a pull request against `develop`.
2. **CI** runs the tests (macOS, Windows, Linux), the secret scan and a build of the console files.
3. **Automatic AI review: currently off** (no `ANTHROPIC_API_KEY` secret, so it skips itself). If the secret is
   added, `.github/workflows/ai-review-request.yml` then `ai-review.yml` post one comment with a verdict and
   findings, and a label:
   - `ai-review: looks safe`: nothing that matters found.
   - `ai-review: needs attention`: read the findings before deciding.
   - `ai-review: dangerous`: malicious code, a secret, or an attempt to steer the reviewer. The "AI review" run fails
     (Actions tab).
   It reads the diff through the API, never runs the contributor's code, and only advises.
4. **Review with Claude Code (the current review route, for every pull request).** In your local clone, start
   Claude Code and ask it to review the pull request, for example:
   - `/code-review <PR number>`: bugs and correctness
   - `/security-review`: security, after `gh pr checkout <PR number>`
   - or just: "review PR #12 for safety and whether it follows CONTRIBUTING.md"
   Never run a contributor's code on your own machine before the review says it's safe. Console-side (`ps5/`)
   changes also need an in-game test on a backed-up save.
5. **Decide.** Approve and **squash-merge** into `develop` (one line per pull request in the release notes), ask
   for changes, or close.

## Weekly release

- Every Monday at 09:00 UTC, `weekly-release.yml` checks whether `develop` has anything new. If it does, it opens
  (or refreshes) a pull request **"Release vX.Y.Z"** from `release/vX.Y.Z` to `main` that bumps `VERSION` and adds
  the week's changes to `CHANGELOG.md`. You can also run it by hand: Actions > Weekly release PR > Run workflow.
- Check that every included pull request was reviewed (they're linked from their numbers), then merge it.
- Merging runs `release.yml`: it builds the console files on GitHub's servers, tags `vX.Y.Z`, publishes the GitHub
  release with `lucia_companion.elf`, `shvi_memprobe.elf` and `SHA256SUMS`.
  Installers and `lucia update` fetch from the newest release.
- No changes that week means no release pull request.
- `main` gets each release as one squashed commit, so `develop` never needs syncing: the job compares contents, and
  takes `VERSION` and `CHANGELOG.md` from `main`. Release notes come from pull request titles; don't edit those two
  files on `develop`.
- Don't fix things directly on `main`. If you had to, merge `main` into `develop` with a merge commit; until then the
  weekly job stops with an error instead of undoing the fix.

## One-time repository setup (done when the repository was created)

- Optional, **not set**: secret **`ANTHROPIC_API_KEY`** (Settings > Secrets and variables > Actions), an Anthropic
  API key that turns on the automatic AI review. Without it, pull requests are reviewed with Claude Code (step 4). Set a monthly spend limit for it in the Anthropic console. A typical review costs cents; a very large pull
  request can cost more. Optional variable `REVIEW_MODEL` overrides the model (default `claude-opus-5-5`).
- Branch protection on `main` and `develop`: pull request required, 1 approving review from code owners, status
  checks "Secret scan", "Tests" and "Build console files" required.
- Settings > Actions > General: "Allow GitHub Actions to create and approve pull requests" on (for the weekly
  release pull request). Fork pull request workflows need approval for first-time contributors (the default).
- Private vulnerability reporting on (Settings > Security).

## Takedowns

Rockstar's parent company has filed many takedown notices against GTA VI projects on GitHub. If this repository
receives one, GitHub disables it and emails the owner. Keep a local clone and the release files backed up.
