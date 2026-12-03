#!/usr/bin/env python3
"""
upstream_watch.py - detect upstream changes this reconstruction has to follow.

Compares upstream state against the pins already recorded in this repository, so bumping a pin
is what clears an alert:

  mt-runtimes-npm   latest @maustec/mt-runtimes on npm   vs  MT_RUNTIMES_VERSION (ci.yml)
  core-api          mt-runtimes catalog "core" current   vs  MTA_VERSION (include/mt_actions.h),
                    and its fingerprint                  vs  core_api_fingerprint (upstream-watch.json)
  firmware-release  highest edge-o-matic-3000 release    vs  FIRMWARE_REF (ci.yml)
  firmware-submodule firmware default branch lib/mt-actions commit
                                                         vs  firmware_mt_actions_sha (upstream-watch.json)
  eom-plugins       MausTec/eom-plugins default branch   vs  EOM_PLUGINS_REF (ci.yml), or
                    eom_plugins_acknowledged_head (upstream-watch.json) for a head
                    reviewed and deliberately not adopted
  mt-actions-repo   whether MausTec/mt-actions is public again (it has been gone since 2026)

Usage:
  upstream_watch.py               print a report (needs the `gh` CLI, authenticated)
  upstream_watch.py --issues      also open / update / close one GitHub issue per check
                                  (in $GITHUB_REPOSITORY, or --repo owner/name)

Exit status is 0 when every check ran (drift or not), 1 when a check could not run.
"""

import argparse
import json
import os
import re
import subprocess
import sys
import urllib.request

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CI_YML = os.path.join(ROOT, ".github", "workflows", "ci.yml")
STATE = os.path.join(ROOT, ".github", "upstream-watch.json")
HEADER = os.path.join(ROOT, "include", "mt_actions.h")

FIRMWARE = "MausTec/edge-o-matic-3000"
RUNTIMES = "MausTec/mt-runtimes"
PLUGINS = "MausTec/eom-plugins"
LABEL = "upstream-watch"


# ---------------------------------------------------------------------------
# Local pins
# ---------------------------------------------------------------------------


def ci_env(name):
    with open(CI_YML) as f:
        m = re.search(r"^\s+%s:\s*([^\s#]+)" % re.escape(name), f.read(), re.M)
    if not m:
        raise RuntimeError("%s not found in ci.yml" % name)
    return m.group(1).strip("\"'")


def mta_version():
    with open(HEADER) as f:
        m = re.search(r'#define\s+MTA_VERSION\s+"([^"]+)"', f.read())
    if not m:
        raise RuntimeError("MTA_VERSION not found in %s" % HEADER)
    return m.group(1)


def state():
    with open(STATE) as f:
        return json.load(f)


# ---------------------------------------------------------------------------
# Upstream
# ---------------------------------------------------------------------------


def gh(*args, input=None):
    r = subprocess.run(["gh"] + list(args), input=input, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError("gh %s: %s" % (" ".join(args[:2]), (r.stderr or r.stdout).strip()))
    return r.stdout


def gh_api(path):
    return json.loads(gh("api", "-H", "Accept: application/vnd.github+json", path))


def gh_api_status(path):
    """HTTP status of a GET (200 / 404 / ...), without raising."""
    r = subprocess.run(["gh", "api", "-i", path], capture_output=True, text=True)
    m = re.match(r"HTTP/\S+\s+(\d+)", r.stdout or "")
    return int(m.group(1)) if m else None


def npm_latest(pkg):
    url = "https://registry.npmjs.org/%s" % pkg.replace("/", "%2f")
    req = urllib.request.Request(url, headers={"Accept": "application/vnd.npm.install-v1+json"})
    with urllib.request.urlopen(req, timeout=30) as r:
        return json.load(r)["dist-tags"]["latest"]


def default_branch_sha(repo):
    branch = gh_api("repos/%s" % repo)["default_branch"]
    return gh_api("repos/%s/commits/%s" % (repo, branch))["sha"]


def short(sha):
    return sha[:7]


def md(text):
    """Upstream-controlled text, made inert in an issue: no code-span breakouts, @mentions or
    #references (a zero-width space after @ and #)."""
    text = str(text).replace("`", "'").replace("\r", " ").replace("\n", " ")
    return text.replace("@", "@\u200b").replace("#", "#\u200b")


def version_key(tag):
    """'v2.1.0-rc.1' -> sortable key; a release sorts above its prereleases."""
    m = re.match(r"^v?(\d+)\.(\d+)\.(\d+)(?:-([0-9A-Za-z.-]+))?", tag)
    if not m:
        return None
    nums = tuple(int(x) for x in m.group(1, 2, 3))
    pre = m.group(4)
    if pre is None:
        return nums + ((1,),)
    parts = tuple((0, int(p), "") if p.isdigit() else (1, 0, p) for p in pre.split("."))
    return nums + ((0,) + parts,)


# ---------------------------------------------------------------------------
# Checks: each returns (key, title, pinned, upstream, details) with title None when in sync
# ---------------------------------------------------------------------------


def check_runtimes_npm():
    pinned, latest = ci_env("MT_RUNTIMES_VERSION"), npm_latest("@maustec/mt-runtimes")
    title = None
    if pinned != latest:
        title = "mt-runtimes %s published on npm (CI pins %s)" % (latest, pinned)
    details = (
        "`@maustec/mt-runtimes` latest is **%s**; `MT_RUNTIMES_VERSION` in ci.yml is **%s**.\n\n"
        "Run the differential suites against the new package and bump the pin if they pass. "
        "Diff its `wasm/mtp-core.sha256` against the old one: if the WASM is unchanged only the "
        "JS glue / descriptors moved." % (latest, pinned)
    )
    return "mt-runtimes-npm", title, pinned, latest, details


def check_core_api():
    pinned = mta_version()
    catalog = json.loads(gh("api", "-H", "Accept: application/vnd.github.raw",
                            "repos/%s/contents/api/catalog.json" % RUNTIMES))
    current = [v for v in catalog["core"]["versions"] if v.get("status") == "current"]
    if not current:
        raise RuntimeError("mt-runtimes catalog lists no current core version")
    upstream, fingerprint = current[-1]["version"], current[-1].get("fingerprint", "")
    known = state().get("core_api_fingerprint", "")
    title = None
    if upstream != pinned:
        title = "mt-actions core API %s published (we reconstruct %s)" % (md(upstream), pinned)
    elif fingerprint != known:
        title = "mt-actions core API %s republished with a new fingerprint" % md(upstream)
    details = (
        "mt-runtimes `api/catalog.json` lists core **%s** (fingerprint `%s`) as current; "
        "`MTA_VERSION` is **%s**, last handled fingerprint `%s` (`core_api_fingerprint` in "
        "`.github/upstream-watch.json`).\n\n"
        "Fetch the core descriptor and diff it against `python3 scripts/gen_plugin_api.py --core`. "
        "Check `wasm/mtp-core.sha256` in mt-runtimes for a runtime (code) change."
        % (md(upstream), md(fingerprint), pinned, known)
    )
    return "core-api", title, pinned, "%s@%s" % (upstream, fingerprint[:12]), details


def check_firmware_release():
    pinned = ci_env("FIRMWARE_REF")
    pinned_key = version_key(pinned)
    if pinned_key is None:
        raise RuntimeError("FIRMWARE_REF %r is not a version tag" % pinned)
    releases = gh_api("repos/%s/releases?per_page=30" % FIRMWARE)
    tags = [r["tag_name"] for r in releases if not r.get("draft") and version_key(r["tag_name"])]
    if not tags:
        raise RuntimeError("no versioned releases found in %s" % FIRMWARE)
    # Highest version, so a later 2.0.x backport does not count as newer than 2.1.0-rc.1.
    newest = max(tags, key=version_key)
    title = None
    if version_key(newest) > pinned_key:
        title = "Firmware %s released (CI builds %s)" % (md(newest), pinned)
    details = (
        "Highest `%s` release is **%s**; `FIRMWARE_REF` is **%s**.\n\n"
        "Check which `lib/mt-actions` commit the new tag pins, whether a new "
        "`api/edge-o-matic/eom3k/<version>.json` was published, and whether the release image "
        "needs to be compared against this reconstruction." % (FIRMWARE, md(newest), pinned)
    )
    return "firmware-release", title, pinned, newest, details


def check_firmware_submodule():
    pinned = state()["firmware_mt_actions_sha"]
    entry = gh_api("repos/%s/contents/lib/mt-actions" % FIRMWARE)
    upstream = entry["sha"]
    title = None
    if upstream != pinned:
        title = "Firmware bumped lib/mt-actions to %s" % short(upstream)
    log = gh_api("repos/%s/commits?path=lib/mt-actions&per_page=1" % FIRMWARE)
    last = ""
    if log:
        c = log[0]
        last = "\n\nLast firmware commit touching it: %s (%s): %s" % (
            short(c["sha"]), md(c["commit"]["committer"]["date"]),
            md(c["commit"]["message"].split("\n")[0]))
    details = (
        "The firmware's default branch pins `lib/mt-actions` at **%s**; the last one handled here "
        "is **%s** (`firmware_mt_actions_sha` in `.github/upstream-watch.json`).%s"
        % (upstream, pinned, last)
    )
    return "firmware-submodule", title, short(pinned), short(upstream), details


def check_eom_plugins():
    pinned = ci_env("EOM_PLUGINS_REF")
    acked = state().get("eom_plugins_acknowledged_head", "")
    head = default_branch_sha(PLUGINS)
    title = None
    if not head.startswith(pinned) and head != acked:
        title = "eom-plugins moved to %s (CI pins %s)" % (short(head), pinned)
    details = (
        "`%s` default branch is at **%s**; `EOM_PLUGINS_REF` is **%s**.\n\n"
        "Rerun the reference-plugin differential test against the new head and bump the pin. "
        "To keep the pin, record the head as `eom_plugins_acknowledged_head` in "
        "`.github/upstream-watch.json`." % (PLUGINS, head, pinned)
    )
    return "eom-plugins", title, pinned, short(head), details


def check_mt_actions_repo():
    status = gh_api_status("repos/MausTec/mt-actions")
    if status is None:
        raise RuntimeError("could not query MausTec/mt-actions")
    if status not in (200, 404):
        raise RuntimeError("MausTec/mt-actions returned HTTP %d" % status)
    title = None
    if status == 200:
        title = "MausTec/mt-actions is public again"
    details = (
        "`GET repos/MausTec/mt-actions` returned HTTP %d. If the upstream source is back, diff it "
        "against this reconstruction." % status
    )
    return "mt-actions-repo", title, "404", str(status), details


CHECKS = [
    check_runtimes_npm,
    check_core_api,
    check_firmware_release,
    check_firmware_submodule,
    check_eom_plugins,
    check_mt_actions_repo,
]


# ---------------------------------------------------------------------------
# Issues
# ---------------------------------------------------------------------------


def marker(key):
    return "<!-- upstream-watch:%s -->" % key


def value_marker(value):
    return "<!-- upstream-watch-value:%s -->" % re.sub(r"[^0-9A-Za-z._@+-]", "_", str(value))


def find_issues(repo, key):
    issues = json.loads(gh("issue", "list", "-R", repo, "--label", LABEL, "--state", "all",
                           "--limit", "200", "--json", "number,state,title,body"))
    return [i for i in issues if marker(key) in (i.get("body") or "")]


def sync_issue(repo, key, title, upstream, details):
    issues = find_issues(repo, key)
    open_issues = [i for i in issues if i["state"] == "OPEN"]
    body = "%s\n%s\n%s\n\n_Opened by the Upstream watch workflow._" % (
        marker(key), value_marker(upstream), details)

    if title is None:
        for i in open_issues:
            gh("issue", "close", str(i["number"]), "-R", repo, "--comment",
               "Pins now match upstream; closing.")
            print("  closed #%d" % i["number"])
        return

    if open_issues:
        i = open_issues[0]
        if value_marker(upstream) not in i["body"]:
            gh("issue", "edit", str(i["number"]), "-R", repo, "--title", title, "--body-file", "-",
               input=body)
            gh("issue", "comment", str(i["number"]), "-R", repo, "--body",
               "Upstream moved again: now **%s**." % md(upstream))
            print("  updated #%d" % i["number"])
        return

    if any(value_marker(upstream) in (i.get("body") or "") for i in issues):
        print("  already handled (closed issue for this value)")
        return

    url = gh("issue", "create", "-R", repo, "--title", title, "--label", LABEL,
             "--body-file", "-", input=body).strip()
    print("  opened %s" % url)


# ---------------------------------------------------------------------------


def cell(value):
    return md(value).replace("|", "\\|")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    ap.add_argument("--issues", action="store_true", help="open/update/close GitHub issues")
    ap.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY"))
    a = ap.parse_args()

    if a.issues:
        if not a.repo:
            ap.error("--issues needs --repo or GITHUB_REPOSITORY")
        try:
            gh("label", "create", LABEL, "-R", a.repo, "--force", "--color", "c5def5",
               "--description", "Upstream change detected by the Upstream watch workflow")
        except RuntimeError as e:
            print("label: %s" % e, file=sys.stderr)

    failed = False
    rows = []
    for check in CHECKS:
        try:
            key, title, pinned, upstream, details = check()
        except Exception as e:  # noqa: BLE001 - report every failing check, keep going
            failed = True
            print("[%s] ERROR: %s" % (check.__name__, e), file=sys.stderr)
            rows.append("| %s | | | error: %s |" % (check.__name__, cell(e)))
            continue
        status = "DRIFT: " + title if title else "in sync"
        print("[%s] %s -> %s: %s" % (key, pinned, upstream, status))
        rows.append("| %s | %s | %s | %s |" % (key, cell(pinned), cell(upstream), cell(title or "in sync")))
        if a.issues:
            try:
                sync_issue(a.repo, key, title, upstream, details)
            except Exception as e:  # noqa: BLE001
                failed = True
                print("  issue sync failed: %s" % e, file=sys.stderr)

    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a") as f:
            f.write("| Check | Pinned | Upstream | Status |\n| --- | --- | --- | --- |\n")
            f.write("\n".join(rows) + "\n")

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
