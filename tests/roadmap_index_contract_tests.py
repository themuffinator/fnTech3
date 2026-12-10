# SPDX-License-Identifier: GPL-2.0-or-later
"""Contract test keeping docs/fntech3/ROADMAP.md synced with docs/fntech3/roadmap/."""

from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DOCS_INDEX = ROOT / "docs" / "README.md"
ROADMAP_INDEX = ROOT / "docs" / "fntech3" / "ROADMAP.md"
ROADMAP_DIR = ROOT / "docs" / "fntech3" / "roadmap"

TASK_ID = r"[A-Z][A-Z0-9]*-\d+"
CHECKBOX_RE = re.compile(rf"^- \[( |x)\] \*\*({TASK_ID}) — ", re.M)
CHECKPOINT_ROW_RE = re.compile(rf"^\| ({TASK_ID}) — [^|]+ \|", re.M)
OPEN_LINE_RE = re.compile(rf"^- \*\*({TASK_ID})\*\* ", re.M)
CLOSED_LINE_RE = re.compile(r"^Closed: (.+)\.$", re.M)
CATEGORY_ROW_RE = re.compile(
    r"^\| \[[^\]]+\]\(#([a-z0-9-]+)\) \| [^|]+ \| ([^|]+) \|", re.M
)
LINK_RE = re.compile(r"\]\(([^)\s]+)\)")


def heading_slug(heading: str) -> str:
    return re.sub(r"[^\w\- ]", "", heading.strip().lower()).replace(" ", "-")


def document_headings(text: str) -> set[str]:
    return {
        heading_slug(line.lstrip("#"))
        for line in text.splitlines()
        if re.match(r"#{1,6} ", line)
    }


def h2_sections(text: str) -> dict[str, str]:
    parts = re.split(r"^## (.+)$", text, flags=re.M)
    return {heading_slug(parts[i]): parts[i + 1] for i in range(1, len(parts), 2)}


class RoadmapIndexContractTests(unittest.TestCase):
    def assert_links_resolve(self, doc_path: Path, text: str) -> None:
        rel = doc_path.relative_to(ROOT).as_posix()
        for target in LINK_RE.findall(text):
            if re.match(r"[a-z][a-z0-9+.-]*:", target):
                continue
            base, _, anchor = target.partition("#")
            dest = doc_path if not base else (doc_path.parent / base).resolve()
            self.assertTrue(dest.exists(), f"{rel} links to missing target {target}")
            if anchor and dest.is_file() and dest.suffix == ".md":
                self.assertIn(
                    anchor,
                    document_headings(dest.read_text(encoding="utf-8")),
                    f"{rel} links to missing heading {target}",
                )

    def test_roadmap_index_and_category_documents_stay_in_sync(self) -> None:
        self.assertTrue(ROADMAP_INDEX.is_file(), "docs/fntech3/ROADMAP.md missing")
        self.assertIn(
            "(fntech3/ROADMAP.md)",
            DOCS_INDEX.read_text(encoding="utf-8"),
            "docs/README.md must link to fntech3/ROADMAP.md",
        )

        index_text = ROADMAP_INDEX.read_text(encoding="utf-8")
        self.assertIsNone(
            CHECKBOX_RE.search(index_text),
            "Task checkboxes belong in docs/fntech3/roadmap/<category>.md, not ROADMAP.md",
        )
        self.assert_links_resolve(ROADMAP_INDEX, index_text)

        detail_docs = sorted(ROADMAP_DIR.glob("*.md"))
        self.assertTrue(detail_docs, "docs/fntech3/roadmap/ holds no documents")

        linked_docs = set(re.findall(r"\]\(roadmap/([a-z0-9-]+\.md)", index_text))
        unlinked = sorted({doc.name for doc in detail_docs} - linked_docs)
        self.assertEqual(
            unlinked,
            [],
            f"ROADMAP.md does not link roadmap documents: {unlinked}",
        )

        index_sections = h2_sections(index_text)
        dashboard_rows = dict(CATEGORY_ROW_RE.findall(index_text))
        all_tasks: dict[str, bool] = {}

        for detail in detail_docs:
            text = detail.read_text(encoding="utf-8")
            self.assert_links_resolve(detail, text)

            checkbox_matches = CHECKBOX_RE.findall(text)
            if not checkbox_matches:
                continue

            tasks = {tid: (mark == "x") for mark, tid in checkbox_matches}
            self.assertEqual(
                len(tasks),
                len(checkbox_matches),
                f"Duplicate task checkbox ID in roadmap/{detail.name}",
            )

            checkpoint_ids = CHECKPOINT_ROW_RE.findall(text)
            self.assertEqual(
                checkpoint_ids,
                list(tasks.keys()),
                f"Checkpoint table IDs in roadmap/{detail.name} differ from task checkboxes",
            )

            owners = [
                slug
                for slug, body in index_sections.items()
                if f"](roadmap/{detail.name})" in body
            ]
            self.assertEqual(
                len(owners),
                1,
                f"Exactly one H2 section in ROADMAP.md must link roadmap/{detail.name}: {owners}",
            )

            section_slug = owners[0]
            body = index_sections[section_slug]
            listed_open = OPEN_LINE_RE.findall(body)
            closed_match = CLOSED_LINE_RE.search(body)
            listed_closed = closed_match.group(1).split(", ") if closed_match else []

            want_open = [tid for tid, done in tasks.items() if not done]
            want_closed = [tid for tid, done in tasks.items() if done]
            self.assertEqual(
                listed_open,
                want_open,
                f"{section_slug}: open tasks differ from roadmap/{detail.name}",
            )
            self.assertEqual(
                listed_closed,
                want_closed,
                f"{section_slug}: closed tasks differ from roadmap/{detail.name}",
            )

            families = list(dict.fromkeys(tid.rsplit("-", 1)[0] for tid in tasks))
            expected_counts = ", ".join(
                f"{sum(done for tid, done in tasks.items() if tid.startswith(prefix + '-'))} / "
                f"{sum(tid.startswith(prefix + '-') for tid in tasks)}"
                for prefix in families
            )
            self.assertIn(section_slug, dashboard_rows, f"Missing dashboard row for #{section_slug}")
            self.assertEqual(
                dashboard_rows[section_slug].strip(),
                expected_counts,
                f"Dashboard count for #{section_slug} disagrees with roadmap/{detail.name}",
            )

            for tid in tasks:
                self.assertNotIn(
                    tid,
                    all_tasks,
                    f"Task {tid} is defined in multiple roadmap category documents",
                )
            all_tasks.update(tasks)

        total = len(all_tasks)
        closed = sum(all_tasks.values())
        expected_summary = f"| Roadmap tasks closed | **{closed} / {total}** ({total - closed} open) |"
        self.assertIn(
            expected_summary,
            index_text,
            f"Progress overview must contain {expected_summary!r}",
        )


if __name__ == "__main__":
    unittest.main()
