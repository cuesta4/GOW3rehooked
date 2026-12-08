"""Triage an issue from the "Bug or feature request" form: title prefix, label, and comments for a missing kind, a missing log or dump, or non-English text."""
import json
import os
import re
import subprocess

README = "https://github.com/cuesta4/GOW3rehooked#reporting-bugs"
KIND = re.compile(r"### What are you reporting\?\s*\n+\s*(\S[^\n]*)")
LOG = re.compile(r"user-attachments/files/\d+/gow3\.log\)", re.I)
DUMP = re.compile(r"user-attachments/files/\d+/[^)\s]*(crash|\.dmp)[^)\s]*\)", re.I)
CRASH = re.compile(r"\b(crash\w*|closed|closes|fechou)\b", re.I)
FOREIGN_WORDS = [
    "o", "jogo", "com", "da", "para", "uma", "congela", "em", "quando", "na", "que", "sempre", "continua", "não", "sem", "ao", "depois", "problema", "agora", "seria", "e", "de", "do",
    "el", "la", "los", "las", "y", "en", "por", "con", "pero", "es", "del", "también", "cuando", "sin", "está",
]
FOREIGN = re.compile(r"\b(" + "|".join(FOREIGN_WORDS) + r")\b", re.I)
COMMON_EN = re.compile(r"\b(the|and|is|to|of|it|in|that|this|for|with|when|i|my|you|are|was|but|have|on|be|not|from|so|they)\b", re.I)
HEADING = re.compile(r"(?m)^###.*$")
URL = re.compile(r"https?://\S+")
PREFIX = {"bug": ("[BUG] ", "bug"), "feature": ("[FEATURE REQUEST] ", "enhancement")}
ENGLISH = "Please use english."
NOTICE = f"Please read the README on how to open issues.\n\n{README}"
SELECT = "Please state the nature of your issue."
MARKS = {ENGLISH: "<!-- issue-triage:english -->", NOTICE: "<!-- issue-triage:notice -->", SELECT: "<!-- issue-triage:select -->"}


def kind_of(body):
    m = KIND.search(body)
    line = re.sub(r"^[\W_]+", "", m.group(1)).lower() if m else ""
    return "bug" if line.startswith("bug") else "feature" if line.startswith(("feature", "enhancement")) else None


def is_foreign(title, body):
    # 4 distinct foreign words, at least twice as many as common English ones. Form headings are skipped, so the template does not count as English.
    text = URL.sub(" ", HEADING.sub(" ", f"{title}\n{body}"))
    foreign = len({m.lower() for m in FOREIGN.findall(text)})
    english = len({m.lower() for m in COMMON_EN.findall(text)})
    return foreign >= 4 and foreign >= 2 * english


def messages(kind, title, body):
    out = [ENGLISH] if is_foreign(title, body) else []
    if kind is None:
        return out + [SELECT]
    if kind == "bug":
        missing_log = not LOG.search(body)
        missing_dump = bool(CRASH.search(f"{title}\n{body}")) and not DUMP.search(body)
        if missing_log or missing_dump:
            out.append(NOTICE)
    return out


def main():
    env = os.environ
    repo, number, title, body = env["REPO"], env["NUMBER"], env["TITLE"], env["BODY"]
    if not KIND.search(body):
        return

    def gh(*args, **kwargs):
        return subprocess.run(["gh", *args], check=True, text=True, capture_output=True, **kwargs).stdout

    kind = kind_of(body)
    if kind:
        prefix, label = PREFIX[kind]
        clean = re.sub(r"^(\s*\[(bug|feature request)\]\s*)+", "", title, flags=re.I)
        current = [x["name"] for x in json.loads(gh("issue", "view", number, "--repo", repo, "--json", "labels"))["labels"]]
        other = "enhancement" if label == "bug" else "bug"
        args = ["--remove-label", other] if other in current else []
        gh("issue", "edit", number, "--repo", repo, "--title", prefix + clean, "--add-label", label, *args)
    msgs = messages(kind, title, body)
    if not msgs:
        return
    comments = json.loads(gh("issue", "view", number, "--repo", repo, "--json", "comments"))["comments"]
    seen = "\n".join(c["body"] for c in comments)
    for msg in msgs:
        mark = MARKS[msg]
        if mark not in seen:
            gh("issue", "comment", number, "--repo", repo, "--body-file", "-", input=mark + "\n" + msg)


if __name__ == "__main__":
    main()
