#!/usr/bin/env python3
"""Publish docs/wiki/*.md to the GitHub wiki.

This is the scripted form of the procedure documented in
``docs/wiki/README.md``: clone ``Sse42Hv.wiki.git``, render every page (the only
change is that ``../screenshots/`` and ``../logo/`` become ``images/``, with the
files copied into the clone), compare the result against the sources, commit and
optionally push.  ``tools/wiki_check.py`` is the authority for the rules and is
run before the commit, so a broken page cannot be published.

``docs/wiki/README.md`` is the directory's own README, not a wiki page, and is
not published.

Examples
--------
    python tools/wiki_publish.py                     # render into the local clone
    python tools/wiki_publish.py --push              # commit and push
    python tools/wiki_publish.py --wiki-dir ../Sse42Hv.wiki --push
"""

import argparse
import os
import shutil
import subprocess
import sys

import wiki_check

REPO_ROOT = wiki_check.REPO_ROOT
REPO_SLUG = wiki_check.REPO_SLUG
DEFAULT_REMOTE = "https://github.com/%s.wiki.git" % REPO_SLUG
WIKI_URL = wiki_check.WIKI_URL


def run(args, cwd=None, check=True):
    """Run a command and return its stdout, failing loudly."""
    result = subprocess.run(
        args, cwd=cwd, capture_output=True, text=True, encoding="utf-8"
    )
    if check and result.returncode != 0:
        sys.stderr.write(
            "command failed (%d): %s\n%s\n%s\n"
            % (result.returncode, " ".join(args), result.stdout, result.stderr)
        )
        raise SystemExit(1)
    return result.stdout


def ensure_clone(wiki_dir, remote, allow_dirty):
    if not os.path.isdir(os.path.join(wiki_dir, ".git")):
        print("cloning %s -> %s" % (remote, wiki_dir))
        os.makedirs(os.path.dirname(os.path.abspath(wiki_dir)) or ".", exist_ok=True)
        run(["git", "clone", remote, wiki_dir])
        return

    status = run(["git", "-C", wiki_dir, "status", "--porcelain"]).strip()
    if status and not allow_dirty:
        raise SystemExit(
            "%s has uncommitted changes:\n%s\ncommit, stash or discard them "
            "first (or pass --allow-dirty)" % (wiki_dir, status)
        )
    run(["git", "-C", wiki_dir, "fetch", "origin"], check=False)
    current = run(["git", "-C", wiki_dir, "rev-parse", "--abbrev-ref", "HEAD"]).strip()
    if current != "master":
        raise SystemExit("%s is on '%s', not master" % (wiki_dir, current))
    before = run(["git", "-C", wiki_dir, "rev-parse", "HEAD"]).strip()
    run(["git", "-C", wiki_dir, "merge", "--ff-only", "origin/master"], check=False)
    after = run(["git", "-C", wiki_dir, "rev-parse", "HEAD"]).strip()
    if before != after:
        print("fast-forwarded the wiki clone %s -> %s" % (before[:8], after[:8]))


def collect_images():
    """Relative image targets used by any page, as (target, source path)."""
    found = {}
    for name in wiki_check.pages():
        path = os.path.join(wiki_check.WIKI_DIR, name)
        for _, target in wiki_check.iter_links(path):
            if target.startswith(("http://", "https://", "#", "mailto:")):
                continue
            if "/" not in target:
                continue
            target = target.split("#")[0]
            source = os.path.normpath(os.path.join(wiki_check.WIKI_DIR, target))
            if not wiki_check.is_publishable_image(source):
                raise SystemExit(
                    "%s: '%s' is not an image under docs/screenshots/ or "
                    "docs/logo/ - the publish step cannot carry it"
                    % (name, target)
                )
            if not os.path.isfile(source):
                raise SystemExit("%s: '%s' does not exist" % (name, target))
            found[os.path.basename(source)] = source
    return found


def git_identity_args(wiki_dir):
    """Identity overrides for the commit.

    A fresh wiki clone has no ``user.name``/``user.email`` of its own, and a
    machine may have no global identity.  Rather than fail with git's advice
    message, inherit the identity the repository checkout uses.  When neither
    is configured, let git report the problem itself.
    """
    email = run(
        ["git", "-C", wiki_dir, "config", "user.email"], check=False
    ).strip()
    if email:
        return []
    args = []
    for key in ("user.name", "user.email"):
        value = run(["git", "-C", REPO_ROOT, "config", key], check=False).strip()
        if not value:
            return []
        args.extend(["-c", "%s=%s" % (key, value)])
    return args


def publish(wiki_dir, prune):
    images_dir = os.path.join(wiki_dir, "images")
    os.makedirs(images_dir, exist_ok=True)

    for basename, source in sorted(collect_images().items()):
        destination = os.path.join(images_dir, basename)
        shutil.copyfile(source, destination)
        print("image  %s" % basename)

    page_set = wiki_check.pages()
    for name in page_set:
        source = os.path.join(wiki_check.WIKI_DIR, name)
        text = wiki_check.render_page(wiki_check.read_text(source))
        wiki_check.write_text(os.path.join(wiki_dir, name), text)
        print("page   %s" % name)

    # The published page set must equal the source page set.  A page whose
    # source was removed is deleted from the clone (it stays in the wiki's own
    # git history, so the deletion is reversible).
    for name in sorted(os.listdir(wiki_dir)):
        if not name.endswith(".md") or name.startswith("_"):
            continue
        if name in page_set:
            continue
        if prune:
            os.remove(os.path.join(wiki_dir, name))
            print("pruned %s (no source in docs/wiki)" % name)
        else:
            raise SystemExit(
                "%s is published but has no source in docs/wiki; re-run with "
                "--prune to delete it" % name
            )


def main():
    default_wiki = os.path.join(
        os.path.dirname(wiki_check.REPO_ROOT), "Sse42Hv_wiki"
    )
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--wiki-dir",
        default=default_wiki,
        help="checkout of Sse42Hv.wiki.git (default: %(default)s)",
    )
    parser.add_argument("--remote", default=DEFAULT_REMOTE, help="wiki remote")
    parser.add_argument(
        "--push", action="store_true", help="commit and push to the wiki remote"
    )
    parser.add_argument(
        "--message",
        default="wiki: publish docs/wiki (Home and the guided pages)",
        help="commit message",
    )
    parser.add_argument(
        "--allow-dirty",
        action="store_true",
        help="publish over an uncommitted wiki clone",
    )
    parser.add_argument(
        "--prune",
        action="store_true",
        help="delete published pages that have no source in docs/wiki",
    )
    args = parser.parse_args()

    wiki_dir = os.path.abspath(args.wiki_dir)
    ensure_clone(wiki_dir, args.remote, args.allow_dirty)
    publish(wiki_dir, args.prune)

    errors = wiki_check.check_published(wiki_dir)
    if errors:
        for error in errors:
            print("FAIL %s" % error)
        raise SystemExit(
            "refusing to commit: the published tree does not match docs/wiki"
        )

    run(["git", "-C", wiki_dir, "add", "-A"])
    staged = run(["git", "-C", wiki_dir, "diff", "--cached", "--name-only"]).strip()
    if staged:
        run(
            ["git", "-C", wiki_dir]
            + git_identity_args(wiki_dir)
            + ["commit", "-m", args.message]
        )
        print("committed:\n%s" % staged)
    else:
        print("nothing to commit - the wiki already matches docs/wiki")
    commit = run(["git", "-C", wiki_dir, "rev-parse", "HEAD"]).strip()
    print("wiki commit %s" % commit)

    if args.push:
        run(["git", "-C", wiki_dir, "push", "origin", "master"])
        print("pushed to %s (master)" % args.remote)
    else:
        print("not pushed (pass --push)")

    print("live pages:")
    for name in wiki_check.pages():
        print("  %s%s" % (WIKI_URL, os.path.splitext(name)[0]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
