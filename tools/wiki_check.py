#!/usr/bin/env python3
"""Check the wiki sources, and optionally the published wiki, for consistency.

The wiki is generated from ``docs/wiki/*.md``; that directory is the source of
truth and is reviewed and diffed with the code.  This script enforces the two
halves of the contract that keeps the two in step:

  source mode (default, no network, no build)
    * ``Home.md`` exists and its navigation table links every other page;
    * every page links back to ``Home``;
    * every relative link resolves - a repo-relative path
      (``../screenshots/x.png``) must exist in the checkout, and a bare page
      link (``Architecture``) must name a page in the set;
    * every absolute link into this repository
      (``https://github.com/ejtagle/Sse42Hv/blob/master/<path>``) must point at
      a path that exists, and its ``#anchor`` must name a heading in that file;
    * every embedded image comes from one of the two directories the publish
      step copies into the wiki (``docs/screenshots/`` or ``docs/logo/``).

  published mode (``--wiki-dir <clone of Sse42Hv.wiki>``)
    * the ``*.md`` files in the clone are exactly the render of
      ``docs/wiki/*.md`` (byte for byte), so no page exists in one place and not
      the other and no page has drifted;
    * every ``images/...`` reference in a published page has its file.

``README.md`` in ``docs/wiki/`` is the directory's own README (how the pages are
published), not a wiki page, and is excluded from the page set on both sides.

Exit status: 0 when every check passes, 1 with one line per defect otherwise.
"""

import argparse
import os
import re
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WIKI_DIR = os.path.join(REPO_ROOT, "docs", "wiki")

REPO_SLUG = "ejtagle/Sse42Hv"
BLOB_PREFIX = "https://github.com/%s/blob/master/" % REPO_SLUG
TREE_PREFIX = "https://github.com/%s/tree/master/" % REPO_SLUG
WIKI_URL = "https://github.com/%s/wiki/" % REPO_SLUG

#: Files under docs/wiki/ that are not wiki pages.
NOT_PAGES = {"README.md"}

#: Repo-relative image sources the publish step copies into the wiki's images/.
IMAGE_SOURCES = ("../screenshots/", "../logo/")

# A markdown inline link or image: [text](target) / ![alt](target).  The target
# stops at whitespace or a closing parenthesis, which covers every link used
# here (no titles, no parenthesised URLs).
LINK_RE = re.compile(r"!?\[[^\]]*\]\(([^)\s]+)\)")
HEADING_RE = re.compile(r"^(#{1,6})\s+(.*?)\s*#*\s*$")
FENCE_RE = re.compile(r"^\s*(```|~~~)")


def rel(path):
    """Path relative to the repository root, for messages."""
    return os.path.relpath(path, REPO_ROOT).replace(os.sep, "/")


def pages():
    """The wiki page set: docs/wiki/*.md minus the directory README."""
    names = [
        name
        for name in sorted(os.listdir(WIKI_DIR))
        if name.endswith(".md") and name not in NOT_PAGES
    ]
    return names


def is_publishable_image(path):
    """True when the publish step copies this relative target into the wiki."""
    resolved = os.path.normpath(path)
    for source in IMAGE_SOURCES:
        root = os.path.normpath(os.path.join(WIKI_DIR, source))
        if resolved.startswith(root + os.sep):
            return True
    return False


def read_text(path):
    with open(path, "r", encoding="utf-8", newline="") as handle:
        return handle.read()


def write_text(path, text):
    with open(path, "w", encoding="utf-8", newline="") as handle:
        handle.write(text)


def render_page(text):
    """The published form of a page: only the image paths change.

    Sources keep ``../screenshots/...`` so the Markdown also renders in the
    repository view; the wiki clone has no such directory, so the publish step
    copies the images into ``images/`` and rewrites the two prefixes.
    """
    for source in IMAGE_SOURCES:
        text = text.replace("](%s" % source, "](images/")
    return text


def headings(path):
    """ATX headings of a Markdown file, in order, outside fenced code."""
    result = []
    in_fence = False
    for line in read_text(path).splitlines():
        if FENCE_RE.match(line):
            in_fence = not in_fence
            continue
        if in_fence:
            continue
        match = HEADING_RE.match(line)
        if match:
            result.append(match.group(2))
    return result


def slug(text):
    """GitHub's heading anchor for a heading's text (github-slugger)."""
    value = text.strip().lower()
    value = re.sub(r"<[!/a-z].*?>", "", value)
    value = re.sub(
        r"[\u2000-\u206f\u2e00-\u2e7f\\'!\"#$%&()*+,./:;<=>?@\[\]^`{|}~]",
        "",
        value,
    )
    value = re.sub(r"\s", "-", value)
    return value


def anchors(path):
    return {slug(heading) for heading in headings(path)}


def iter_links(path):
    """Yield (line number, target) for every inline link or image."""
    in_fence = False
    for number, line in enumerate(read_text(path).splitlines(), start=1):
        if FENCE_RE.match(line):
            in_fence = not in_fence
            continue
        if in_fence:
            continue
        for match in LINK_RE.finditer(line):
            yield number, match.group(1)


def check_source():
    """Everything that can be checked without the published wiki."""
    errors = []
    page_set = pages()
    if "Home.md" not in page_set:
        errors.append("docs/wiki/Home.md is missing: the wiki needs a home page")
    stems = {os.path.splitext(name)[0] for name in page_set}

    # Every link on every page.
    for name in page_set:
        path = os.path.join(WIKI_DIR, name)
        has_home_link = False
        for number, target in iter_links(path):
            where = "%s:%d" % (rel(path), number)

            if target.startswith("#"):
                if target[1:] not in anchors(path):
                    errors.append(
                        "%s: no heading '%s' on this page" % (where, target[1:])
                    )
                continue

            if target.startswith(("http://", "https://")):
                if target.startswith((BLOB_PREFIX, TREE_PREFIX)):
                    rest = target[len(BLOB_PREFIX):] if target.startswith(
                        BLOB_PREFIX
                    ) else target[len(TREE_PREFIX):]
                    subpath, _, fragment = rest.partition("#")
                    subpath = subpath.rstrip("/")
                    local = os.path.join(REPO_ROOT, subpath)
                    if not os.path.exists(local):
                        errors.append(
                            "%s: '%s' does not exist in the repository"
                            % (where, subpath)
                        )
                    elif fragment and subpath.endswith(".md"):
                        if fragment not in anchors(local):
                            errors.append(
                                "%s: no heading '#%s' in %s"
                                % (where, fragment, subpath)
                            )
                elif target.startswith(WIKI_URL):
                    page = target[len(WIKI_URL):].split("#")[0]
                    if page and page not in stems:
                        errors.append(
                            "%s: wiki link '%s' names no page in docs/wiki"
                            % (where, target)
                        )
                continue

            if target.startswith(("mailto:", "ftp:", "news:")):
                continue

            if "/" in target:
                subpath = target.split("#")[0]
                source = os.path.normpath(os.path.join(WIKI_DIR, subpath))
                if not os.path.isfile(source):
                    errors.append(
                        "%s: relative link '%s' does not resolve in the repository"
                        % (where, target)
                    )
                elif not is_publishable_image(source):
                    # Not fatal for the repository view, but the published wiki
                    # would not carry the file: require an absolute GitHub URL,
                    # or an image under docs/screenshots/ or docs/logo/.
                    errors.append(
                        "%s: relative link '%s' would break in the wiki - use an "
                        "absolute https://github.com/%s/blob/master/ URL, or an "
                        "image under docs/screenshots/ or docs/logo/"
                        % (where, target, REPO_SLUG)
                    )
                continue

            # A bare page link, optionally with an anchor.
            page = target.split("#")[0]
            if page.endswith(".md"):
                page = page[:-3]
            if page not in stems:
                errors.append(
                    "%s: '%s' is not a page in docs/wiki" % (where, target)
                )
            if page == "Home":
                has_home_link = True

        if name != "Home.md" and not has_home_link:
            errors.append(
                "%s: every page must link back to Home (add the navigation line)"
                % rel(path)
            )

    # Home's navigation table must reach every other page.
    home_targets = set()
    for _, target in iter_links(os.path.join(WIKI_DIR, "Home.md")):
        if target.startswith(("http://", "https://", "#", "mailto:")):
            continue
        if "/" in target:
            continue
        page = target.split("#")[0]
        if page.endswith(".md"):
            page = page[:-3]
        home_targets.add(page)
    for stem in sorted(stems):
        if stem == "Home":
            continue
        if stem not in home_targets:
            errors.append(
                "docs/wiki/Home.md: the navigation table does not link '%s'" % stem
            )

    return errors


def check_published(wiki_dir):
    """The published clone must be exactly the render of docs/wiki."""
    errors = []
    if not os.path.isdir(wiki_dir):
        return ["--wiki-dir %s is not a directory" % wiki_dir]

    page_set = pages()
    published = sorted(
        name
        for name in os.listdir(wiki_dir)
        if name.endswith(".md") and not name.startswith("_")
    )
    missing = sorted(set(page_set) - set(published))
    extra = sorted(set(published) - set(page_set))
    for name in missing:
        errors.append("%s: not published" % name)
    for name in extra:
        errors.append(
            "%s: published but not in docs/wiki (delete it or add its source)"
            % name
        )

    for name in page_set:
        source = os.path.join(WIKI_DIR, name)
        target = os.path.join(wiki_dir, name)
        if not os.path.isfile(target):
            continue
        expected = render_page(read_text(source))
        actual = read_text(target)
        if expected != actual:
            exp_lines = expected.splitlines()
            act_lines = actual.splitlines()
            line = 0
            for index in range(max(len(exp_lines), len(act_lines))):
                left = exp_lines[index] if index < len(exp_lines) else "<EOF>"
                right = act_lines[index] if index < len(act_lines) else "<EOF>"
                if left != right:
                    line = index + 1
                    break
            errors.append(
                "%s: published copy differs from the render of docs/wiki/%s "
                "at line %d - re-run tools/wiki_publish.py"
                % (name, name, line)
            )

    # Every image a published page references must exist in the clone.
    for name in published:
        page_path = os.path.join(wiki_dir, name)
        for number, target in iter_links(page_path):
            if not target.startswith("images/"):
                continue
            image = os.path.join(wiki_dir, target.split("#")[0])
            if not os.path.isfile(image):
                errors.append(
                    "%s:%d: published image '%s' is missing"
                    % (name, number, target)
                )

    return errors


def main():
    parser = argparse.ArgumentParser(
        description="Check the wiki sources and, optionally, the published wiki."
    )
    parser.add_argument(
        "--wiki-dir",
        help="a checkout of https://github.com/%s.wiki.git to compare against"
        % REPO_SLUG,
    )
    parser.add_argument(
        "--quiet", action="store_true", help="print nothing on success"
    )
    args = parser.parse_args()

    errors = check_source()
    if args.wiki_dir:
        errors.extend(check_published(os.path.abspath(args.wiki_dir)))

    if errors:
        for error in errors:
            print("FAIL %s" % error)
        print(
            "wiki check: %d defect(s) - see docs/wiki/README.md for the rules"
            % len(errors)
        )
        return 1

    if not args.quiet:
        print(
            "wiki check: OK - %d page(s), every link resolves%s"
            % (
                len(pages()),
                ", the published clone matches docs/wiki"
                if args.wiki_dir
                else "",
            )
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
