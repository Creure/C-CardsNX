"""Tells Discord a build is out (CI's announce job, once both jobs published it).

Two webhooks, both optional (GitHub repo > Settings > Secrets and variables > Actions):
  DISCORD_BUILDS_WEBHOOK  "CardsNX build N is out", with the downloads
  DISCORD_NEWS_WEBHOOK    what changed
Neither set: nothing is sent.

A build whose VERSION is new (and has a release v<number>) is announced from that release's
notes: one field per **Section**, with its announce.png if the release has one. A version is
announced once: the announce workflow (announce.yml, run by hand) can do it before the build
finishes, and leaves the tag announced-v<number> so the build doesn't say it again.
Other builds list the commits since the last one.
"""
import datetime
import json
import os
import re
import subprocess
import sys
import tempfile
import urllib.request
import uuid

REPO = os.environ.get("GITHUB_REPOSITORY", "ad3333m/CardsNX")
BUILD = os.environ.get("HOMENX_BUILD", "")
COLOR = 0xE8547A
NO_PINGS = {"parse": []}
EMOJI = [("smokenx", "🌫️"), ("music", "🎵"), ("picture", "🖼️"), ("look", "🖼️"), ("discord", "💬"),
         ("achiev", "🏆"), ("fix", "🛠️")]


def run(*args):
    return subprocess.run(args, capture_output=True, text=True, encoding="utf-8").stdout.strip()


def previous():
    # This workflow's newest successful run on master (this run hasn't finished, so it's the last one).
    prev = run("gh", "run", "list", "-R", REPO, "--workflow", "switch.yml", "--branch", "master",
               "--status", "success", "--limit", "1", "--json", "headSha", "-q", ".[0].headSha")
    return prev if prev and run("git", "cat-file", "-t", prev) == "commit" else ""


def version(rev="HEAD"):
    return (run("git", "show", f"{rev}:VERSION").splitlines() or [""])[0].strip()


def short(subject):
    # A commit subject is a whole update-log sentence: keep its first part.
    s = re.split(r" \(|; ", subject, maxsplit=1)[0]
    return s if len(s) <= 140 else s[:137].rstrip() + "..."


def changes(prev):
    span = [prev + "..HEAD"] if prev else ["-10"]
    titles = run("git", "log", "--no-merges", "--pretty=format:%s", *span).splitlines()
    return [short(t) for t in titles if t and not t.startswith("Revert")]


def sections(body):
    """**Title** rest-of-line, then '- ' bullets -> [(title, note, [bullets])]; Install/Same-as lines skipped."""
    out = []
    for line in body.splitlines():
        line = line.strip()
        m = re.match(r"\*\*(.+?)\*\*[,:]?\s*(.*)", line)
        if m and not line.startswith("- "):
            if m.group(1).lower() != "install":
                out.append((m.group(1), m.group(2).strip(), []))
            else:
                out.append(None)  # bullets after Install belong to nothing
        elif line.startswith("- ") and out and out[-1]:
            out[-1][2].append(line[2:])
    return [s for s in out if s and s[2]]


def emoji(title):
    t = title.lower()
    return next((e for k, e in EMOJI if k in t), "✨")


def field(title, note, bullets):
    value = (f"*{note}*\n" if note else "") + "\n".join("• " + b for b in bullets)
    if len(value) > 1024:
        value = value[:1020].rsplit("\n", 1)[0] + "\n…"
    return {"name": f"{emoji(title)}  {title}", "value": value}


def post(hook, embed, image=None):
    payload = json.dumps({"username": "Claudey", "allowed_mentions": NO_PINGS, "embeds": [embed]})
    headers = {"User-Agent": "CardsNX-CI"}
    if image:  # the picture goes with the message (attachment://), not as a link Discord has to fetch
        b = uuid.uuid4().hex
        body = (f"--{b}\r\nContent-Disposition: form-data; name=\"payload_json\"\r\n"
                f"Content-Type: application/json\r\n\r\n{payload}\r\n"
                f"--{b}\r\nContent-Disposition: form-data; name=\"files[0]\"; filename=\"announce.png\"\r\n"
                "Content-Type: image/png\r\n\r\n").encode() + open(image, "rb").read() + f"\r\n--{b}--\r\n".encode()
        headers["Content-Type"] = f"multipart/form-data; boundary={b}"
    else:
        body = payload.encode()
        headers["Content-Type"] = "application/json"
    urllib.request.urlopen(urllib.request.Request(hook, data=body, headers=headers), timeout=30).read()


def main():
    builds, news = os.environ.get("BUILDS_HOOK", ""), os.environ.get("NEWS_HOOK", "")
    if not builds and not news:
        print("No Discord webhooks set: nothing announced.")
        return
    prev = previous()
    ver = version()
    stamp = datetime.datetime.now(datetime.timezone.utc).isoformat()
    tag = "v" + ver.split()[0] if ver else ""
    rel = run("gh", "release", "view", tag, "-R", REPO, "--json", "body,url,assets") if tag else ""
    if rel and ver != (version(prev) if prev else ""):
        if run("gh", "api", f"repos/{REPO}/git/ref/tags/announced-{tag}", "-q", ".ref").startswith("refs/"):  # (a 404 prints its JSON)
            print(f"{tag} was announced already.")
            return
        rel = json.loads(rel)
        names = {a["name"] for a in rel["assets"]}
        full = next((n for n in ("CardsNX-full.zip", "HomeNX-full.zip") if n in names), "")
        how = "**Update:** NXToggle, or Settings > Updates"
        if full:
            how += f"\n**New install:** [{full}](https://github.com/{REPO}/releases/download/{tag}/{full}), " \
                   "extracted to the root of the SD card, then restart"
        foot = (f"Build {BUILD}  ·  " if BUILD else "") + "full notes on GitHub"
        embed = {"title": f"🎉  CardsNX v{ver} is out", "url": rel["url"], "color": COLOR,
                 "description": how, "fields": [field(*s) for s in sections(rel["body"])][:25],
                 "footer": {"text": foot}, "timestamp": stamp}
        image = None
        if "announce.png" in names:
            where = tempfile.mkdtemp()
            run("gh", "release", "download", tag, "-R", REPO, "-p", "announce.png", "-D", where)
            image = os.path.join(where, "announce.png")
            if os.path.exists(image):
                embed["image"] = {"url": "attachment://announce.png"}
            else:
                image = None
        while len(json.dumps(embed, ensure_ascii=False)) > 5800 and embed["fields"]:
            embed["fields"].pop()
        if builds and news and builds != news:
            post(news, embed, image)
            post(builds, {"title": f"CardsNX v{ver} is out", "url": rel["url"], "color": COLOR,
                          "description": how, "footer": {"text": foot}, "timestamp": stamp})
        else:
            post(builds or news, embed, image)
        if "--mark" in sys.argv:
            run("gh", "api", f"repos/{REPO}/git/refs", "-f", f"ref=refs/tags/announced-{tag}",
                "-f", f"sha={run('git', 'rev-parse', 'HEAD')}")
        print("Announced", ver)
        return
    downloads = "\n".join([
        "**Update:** NXToggle, or Settings > Updates",
        f"**New install:** [HomeNX-full.zip](https://github.com/{REPO}/releases/download/latest/HomeNX-full.zip)",
    ])
    log = "\n".join("• " + t for t in changes(prev)) or "Small fixes."
    out = {"title": f"CardsNX build {BUILD} is out", "url": f"https://github.com/{REPO}/releases/tag/latest",
           "color": COLOR, "timestamp": stamp}
    if builds and news and builds != news:  # a channel each
        post(builds, dict(out, description=downloads))
        post(news, {"title": f"🛠️  What's new in build {BUILD}", "color": COLOR, "description": log[:3900],
                    "timestamp": stamp})
    else:  # one channel: one message (Discord's limit is 4096)
        post(builds or news, dict(out, description=(downloads + "\n\n**What's new**\n" + log)[:3900]))
    print("Announced build", BUILD)


if __name__ == "__main__":
    main()
