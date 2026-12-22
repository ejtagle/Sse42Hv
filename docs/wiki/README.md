# The wiki sources: `docs/wiki/*.md`

Every page of the project wiki
(<https://github.com/ejtagle/Sse42Hv/wiki>) is generated from a Markdown file in
this directory.  Keeping the sources in the repository is deliberate: the wiki is
reviewed and diffed with the code, and a claim that the repository changes can be
corrected in the same commit that changes the code.

**This file is the directory's README, not a wiki page.**  Every other `*.md`
here is published; `README.md` is excluded from the page set on both sides by
`tools/wiki_check.py`.

## The pages

| Source | Published title | What it is |
|---|---|---|
| `Home.md` | Home | the entry point: what the project is, the status table, the navigation table |
| `Booting-under-the-hypervisor.md` | Booting under the hypervisor | the boot screenshots with per-image provenance and "what this proves" |
| `Architecture.md` | Architecture | how the hypervisor works |
| `Emulated-instructions.md` | Emulated instructions | the instruction contract as tables by encoding |
| `Boot-chain.md` | Boot chain | BIOS to OS loader, stage by stage |
| `Installing.md` | Installing | the install flow summarised, linking `docs/INSTALL_FLOW.md` |
| `Tools.md` | Tools | the auxiliary tools |
| `Verification.md` | Verification | what CI proves and what it does not |
| `Limitations.md` | Limitations | the honest list of what has not run |
| `FAQ.md` | FAQ | short answers with the deciding file |

The page title comes from the file name: hyphens become spaces, so
`Emulated-instructions.md` renders as "Emulated instructions" at
`/wiki/Emulated-instructions`.  `Home.md` is the wiki home page.

## The rules a page must follow

These are what `tools/wiki_check.py` enforces, and they exist so a page can be
read both in the repository and on the wiki:

1. **Repository files are linked absolutely**, as
   `https://github.com/ejtagle/Sse42Hv/blob/master/<path>` (add `#anchor` for a
   section).  A relative link to a repo file would render in the repository view
   but break on the wiki, so the checker rejects one.  Every such link's path and
   anchor is checked against the checkout.
2. **Images are embedded relatively**, as `../screenshots/<file>` or
   `../logo/<file>`, which renders in the repository view; the publish step
   copies the file into the wiki's `images/` and rewrites the prefix to
   `images/`.  No other relative path is allowed.
3. **Wiki pages are linked by page name**, as `[Architecture](Architecture)` -
   no `.md`, no path.  The checker requires the name to be a page in this
   directory, requires every page to link back to `Home`, and requires `Home`'s
   navigation table to reach every other page.
4. **Numbers follow the source rule.**  A number that can move (a KAT total, a
   binary size, a measured rate) is either linked to the file that owns it or
   stated with the commit it was measured at.  A statement the repository marks
   "unproven" is marked unproven on the page.  Nothing is invented: where the
   repository does not state a fact, the page says so.
5. **Each page ends with its sources** - the repository files that own the
   claims - and with the wiki navigation line.

## Publishing

The publish path is `tools/wiki_publish.py`, the scripted form of the publish
procedure.  It clones `Sse42Hv.wiki.git` (or updates
an existing clone), renders every page, copies the referenced images into
`images/`, runs `tools/wiki_check.py --wiki-dir` over the result, commits, and -
with `--push` - pushes `master`:

```powershell
# render into the local clone without pushing (safe: shows the diff)
python tools\wiki_publish.py

# publish
python tools\wiki_publish.py --push
```

```sh
python3 tools/wiki_publish.py --push
```

The defaults are a clone at `work/Sse42Hv_wiki` (a sibling of the repository
checkout) and the remote `https://github.com/ejtagle/Sse42Hv.wiki.git`; both can
be overridden with `--wiki-dir` and `--remote`.  The script refuses to commit
when the published tree does not match `docs/wiki`, and refuses to overwrite an
uncommitted clone unless `--allow-dirty` is passed.  It is the only supported
publish path: do not edit the wiki clone by hand (the next publish overwrites it,
and the published-mode check compares it against `docs/wiki`).

**A source-only change leaves the live wiki stale.**  Editing a page here (or an
image under `docs/screenshots/` or `docs/logo/`) and pushing the repository does
not update GitHub's copy of the wiki; only `tools/wiki_publish.py --push` does.
Publish before (or together with) the repository push.  Published mode is
enforced on a push to `master`, so a source-only change shows up as a red
`verify` check instead of a silent divergence.

## The check

`tools/wiki_check.py` has two modes:

```powershell
# source mode: no network, no build - this is what verify.yml runs
python tools\wiki_check.py

# published mode: compare a clone of the wiki against the sources
python tools\wiki_check.py --wiki-dir ..\Sse42Hv_wiki
```

Source mode checks the page set, every link (page, relative, and absolute
repository path plus anchor), the `Home` navigation table, and the
link-back-to-`Home` rule.  Published mode additionally requires the clone's
`*.md` files to be **exactly** the render of `docs/wiki/*.md`, byte for byte, and
every referenced `images/...` file to exist - so a page cannot exist in one place
and not the other, and a page cannot silently drift from its source.  A file
named `_*.md` (a GitHub wiki sidebar or footer) is not part of the page set.

`verify.yml` runs the source mode on every push and pull request.  It runs the
published mode on a push to `master` (a shallow clone of the public wiki), so a
source edit that was not republished fails the repository-invariants job.  Pull
requests run source mode only: a contributor cannot publish the wiki from a
fork.  The published-mode half also runs inside `tools/wiki_publish.py`
immediately before the commit, i.e. on every publication.

## Notes

* The wiki repository has no `Home.md` until a page with that name is pushed;
  `tools/wiki_publish.py` creates it like any other page.
* The wiki's own `images/` directory holds the copies the published pages
  reference.  It is not a second source of truth: the files live in
  `docs/screenshots/` and `docs/logo/`, and the publish step copies them.
* If a page and its image disagree, the image is right and the caption is the
  defect; fix the caption here and re-publish.
* The wiki is a **guided tour**, not the authority.  Where a page and the
  repository disagree, the repository is right - `README.md` §8 for what is and
  is not verified.

## Document history

Notes moved from the body:

* The publish path is `tools/wiki_publish.py`, the scripted form of the manual procedure this file used to describe.

| Date | Revision | What changed |
|---|---|---|
| 2026-12-22 | docs/strict-current-state | Body stripped of project dates, commit hashes, run IDs and milestone prose; the provenance moved to the history section. |
| 2026-12-21 | docs/current-state-policy | Restructured to current-state-first per AGENTS.md §11. |
| 2026-12-08 | 8d492b1 | docs(wiki): republish the wiki and gate published mode on master |
| 2026-12-07 | a35e401 | docs(wiki): the guided tour - Home, architecture, instructions, boot chain |
| 2026-12-07 | 2f86a26 | docs(screenshots): version the boot captures and the wiki page with per-image claims |
