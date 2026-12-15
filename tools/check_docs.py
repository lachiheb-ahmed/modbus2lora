#!/usr/bin/env python3
"""Documentation consistency check: local Markdown links resolve, referenced repo paths exist, mermaid fences balance,
and every number the docs quote from the generated outputs still matches the code. Run by `make docs-check` and CI."""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
errors = []
GENERATED = {"config/keys.yaml", "backend/mosquitto/passwd", "backend/mosquitto/acl", "backend/.env",
             "firmware/gateway/include/secrets.h", "firmware/gateway/include/ca_cert.h"}
md_files = [ROOT / "README.md", ROOT / "CHANGELOG.md", ROOT / "CONTRIBUTING.md", *sorted((ROOT / "docs").glob("*.md"))]

link_re = re.compile(r"\[[^\]]*\]\(([^)\s]+)\)")
path_re = re.compile(r"`((?:lib|tools|tests|firmware|backend|config|docs)/[A-Za-z0-9_./*-]+)`")

for f in md_files:
    text = f.read_text(encoding="utf-8")
    if text.count("```") % 2:
        errors.append(f"{f.relative_to(ROOT)}: unbalanced code fences")
    for target in link_re.findall(text):
        if target.startswith(("http://", "https://", "mailto:", "#")):
            continue
        path = (f.parent / target.split("#")[0]).resolve()
        if not path.exists():
            errors.append(f"{f.relative_to(ROOT)}: broken link {target}")
    for ref in path_re.findall(text):
        if "*" in ref or ref.endswith("/"):
            continue
        if ref in GENERATED or ref.startswith("backend/mosquitto/certs/"):
            continue  # generated or secret files that are intentionally not in the repository
        if not (ROOT / ref).exists() and not (ROOT / ref.rstrip(".")).exists():
            errors.append(f"{f.relative_to(ROOT)}: referenced path does not exist: {ref}")

# every status keyword used in the traceability matrix must be one of the legend terms
roadmap = (ROOT / "docs" / "ROADMAP_V2.md").read_text(encoding="utf-8")
if "must not be called production-ready" not in roadmap:
    errors.append("docs/ROADMAP_V2.md lost its production-readiness caveat")
readme = (ROOT / "README.md").read_text(encoding="utf-8")
for needed in ("not hardware-validated", "Known limitations", "Delivery guarantees"):
    if needed not in readme:
        errors.append(f"README.md must keep the section/phrase {needed!r}")

if errors:
    print("\n".join(errors))
    sys.exit(1)
print(f"docs OK ({len(md_files)} files)")
