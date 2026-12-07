# Wiki source: "Booting under the hypervisor"

[`Booting-under-the-hypervisor.md`](Booting-under-the-hypervisor.md) is the source
of the project wiki page **"Booting under the hypervisor"**.  The page shows the
boot screenshots with per-image claims; the provenance record for the images is
[`docs/screenshots/README.md`](../screenshots/README.md).

## State: the wiki repository is not initialised

The GitHub wiki behind `https://github.com/ejtagle/Sse42Hv/wiki` has no
repository yet.  Checked on 2026-12-07 with the cached GitHub credentials:

```
git clone https://github.com/ejtagle/Sse42Hv.wiki.git
remote: Repository not found.
fatal: repository 'https://github.com/ejtagle/Sse42Hv.wiki.git/' not found
```

GitHub creates `Sse42Hv.wiki.git` only after the first page has been saved in
the web UI, so there is nothing to clone or push until that one step is done.
The page here therefore carries image paths relative to `docs/`
(`../screenshots/...`), which render correctly in the GitHub repository view,
and the two images are committed under `docs/screenshots/`.

Nothing about this page lives only in a scratch file: the page, its images and
the image-provenance record are all in git.

## The one step that needs a browser

1. Open <https://github.com/ejtagle/Sse42Hv/wiki>.
2. Click **Create the first page**.
3. Put `Booting under the hypervisor` in the title, anything in the body, and
   click **Save Page**.

That creates the wiki repository.  The placeholder body is replaced by the push
below; if the first page is created under a different title, delete the
placeholder afterwards.

## Then publish this page

From a checkout of this repository (`work/Sse42HvDxe`):

```powershell
git clone https://github.com/ejtagle/Sse42Hv.wiki.git Sse42Hv.wiki
New-Item -ItemType Directory -Force Sse42Hv.wiki\images
Copy-Item docs\screenshots\*.png Sse42Hv.wiki\images\
Copy-Item docs\wiki\Booting-under-the-hypervisor.md Sse42Hv.wiki\
# the wiki page links images as images/..., not ../screenshots/
(Get-Content Sse42Hv.wiki\Booting-under-the-hypervisor.md -Raw) `
    -replace '\.\./screenshots/', 'images/' |
  Set-Content Sse42Hv.wiki\Booting-under-the-hypervisor.md -NoNewline
git -C Sse42Hv.wiki add -A
git -C Sse42Hv.wiki commit -m "Booting under the hypervisor: boot screenshots with per-image claims"
git -C Sse42Hv.wiki push origin master
```

Or with a POSIX shell:

```sh
git clone https://github.com/ejtagle/Sse42Hv.wiki.git Sse42Hv.wiki
mkdir -p Sse42Hv.wiki/images
cp docs/screenshots/*.png Sse42Hv.wiki/images/
sed 's#\.\./screenshots/#images/#g' \
    docs/wiki/Booting-under-the-hypervisor.md > Sse42Hv.wiki/Booting-under-the-hypervisor.md
git -C Sse42Hv.wiki add -A
git -C Sse42Hv.wiki commit -m "Booting under the hypervisor: boot screenshots with per-image claims"
git -C Sse42Hv.wiki push origin master
```

Notes:

* The page title comes from the file name - hyphens become spaces, so
  `Booting-under-the-hypervisor.md` renders as "Booting under the hypervisor".
  Keep the name.
* Check the rendered page after the push: both images must load from
  `images/...`, and the "Status" banner must still link to `README.md` §8 on
  `master`.
* If any caption ever disagrees with its image, the image is right and the
  caption is the defect; fix the caption here and re-push.
