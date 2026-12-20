"""The repository's own Markdown stays navigable: every relative link and #anchor resolves (GitHub's heading anchors), every game profile has its note
(dm/games/<id>/README.md) and a row in the games table of dm/games/README.md, the symptom index (peanuts-docs/agents/symptoms.md) is the one dm/tools/docs_symptoms.py writes from
peanuts-docs/reference, the patch index (peanuts-docs/agents/game-patches.md) is the one dm/tools/docs_patches.py writes from the patch files, host tables and profiles, and the entry points stay short: AGENTS.md at most 1,500 words, each numbered guide in peanuts-docs/agents at most 6,000 (a new finding goes into a game note or a
reference, not into these), and the games gallery of peanuts-docs/reference/nxnative.md (upstream nxnative's README) is the one dm/tools/docs_gallery.py writes from peanuts-docs/images/gallery.tsv. Third-party trees are left out. No game files needed."""
import ast
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
from urllib.parse import unquote

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'dm/tools'))
import docs_symptoms   # noqa: E402
import docs_gallery   # noqa: E402
import docs_patches   # noqa: E402
sys.path.insert(0, str(REPO / 'peanuts/scripts'))   # PEANUTS: upstream docs may link to what Peanuts does not carry (peanuts/scripts/dropped.py, the Switch 2 profiles)
import dropped   # noqa: E402   PEANUTS

SKIP = ('third_party', 'node_modules')
AGENTS_WORDS, GUIDE_WORDS = 1500, 6000


def md_files(root=REPO):
    # tracked and new (not ignored) Markdown files; without git, a walk of the tree
    try:
        out = subprocess.run(['git', 'ls-files', '-co', '--exclude-standard', '*.md'], cwd=root, capture_output=True, text=True, encoding='utf-8', check=True).stdout.split('\n')
        files = [root / p for p in out if p]
    except (OSError, subprocess.CalledProcessError):
        files = [p for p in root.rglob('*.md') if '.git' not in p.relative_to(root).parts]
    return sorted(p for p in files if p.is_file() and not any(s in p.relative_to(root).parts for s in SKIP))


def git_symlinks(root=REPO):   # the files git records as symlinks (mode 120000), as paths under root; none without git
    try: out = subprocess.run(['git', 'ls-files', '-s', '-z'], cwd=root, capture_output=True, check=True).stdout.decode('utf-8', 'replace')
    except (OSError, subprocess.CalledProcessError): return frozenset()
    return frozenset(root / e.split('\t', 1)[1] for e in out.split('\0') if e.startswith('120000 '))


def read(path, symlinks):
    """a Markdown file's text. A file git records as a symlink is read through the link even where the checkout holds the link's target path as plain text
    (Git for Windows' default, core.symlinks false), so its links are checked from the symlink's own folder on every platform, as on Linux and in the tools that
    read the link (the root CLAUDE.md)"""
    for _ in range(40):   # a chain of links; a cycle stops at the limit, as the OS's ELOOP does
        if path not in symlinks or path.is_symlink(): break
        path = Path(os.path.normpath(path.parent / path.read_text(encoding='utf-8').strip()))   # normpath, not resolve: a real link further on is the OS's to follow
        if not path.exists(): return ''   # a dangling link: Linux skips it (md_files keeps files only), so no links to check here either
    return path.read_text(encoding='utf-8', errors='replace')


ANCHORS = {}


def anchors(path, symlinks=frozenset()):   # the anchors GitHub gives the headings of a Markdown file (repeated headings get -1, -2, …)
    if path not in ANCHORS:
        seen, out, fence = {}, set(), False
        for line in read(path, symlinks).split('\n'):
            if line.startswith('```'): fence = not fence
            if fence: continue
            m = re.match(r'#{1,6}\s+(.*?)\s*#*$', line)
            if not m: continue
            s = docs_symptoms.slug(m.group(1)); n = seen.get(s, 0); seen[s] = n + 1
            out.add(s if n == 0 else f'{s}-{n}')
        ANCHORS[path] = out
    return ANCHORS[path]


def links(path, symlinks=frozenset()):   # (line number, target) of every inline link outside code
    text = re.sub(r'```.*?```', lambda m: '\n' * m.group(0).count('\n'), read(path, symlinks), flags=re.S)
    for n, line in enumerate(text.split('\n'), 1):
        line = re.sub(r'`[^`]*`', '', line)
        for m in re.finditer(r'\]\(([^)\s]+)(?:\s+"[^"]*")?\)', line):
            yield n, m.group(1).strip('<>')


def broken_links(root=REPO):   # every relative link or #anchor in root's Markdown that does not resolve, as "<file>:<line>: <target> (why)"
    bad, symlinks = [], git_symlinks(root)
    for p in md_files(root):
        for n, t in links(p, symlinks):
            if re.match(r'[a-z][a-z0-9+.-]*:', t, re.I): continue   # http:, https:, mailto:
            file, _, anchor = t.partition('#')
            dest = (p.parent / unquote(file)).resolve() if file else p
            where = f'{p.relative_to(root).as_posix()}:{n}: {t}'
            if not dest.exists() and dropped.dropped(dest): continue   # PEANUTS: a link into a dropped Switch 2 profile or hook (upstream's note, left as it is)
            if not dest.exists(): bad.append(f'{where} (no such file)'); continue
            if anchor and dest.suffix == '.md' and unquote(anchor).lower() not in anchors(dest, symlinks): bad.append(f'{where} (no such heading)')
    return bad


def git(root, *args, **kw):   # git in a test's own folder: a GIT_DIR or GIT_WORK_TREE of the caller's must not send it to the real repository
    env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
    return subprocess.run(['git', '-c', 'core.hooksPath=/dev/null', *args], cwd=root, env=env, capture_output=True, check=True, **kw)


class Links(unittest.TestCase):
    def test_relative_links_and_anchors_resolve(self):
        bad = broken_links()
        self.assertEqual(bad, [], '\n'.join(bad))

    def test_a_symlinks_links_are_checked_from_its_own_folder(self):
        # the root CLAUDE.md is a symlink to AGENTS.md: a link that is right from the symlink target's folder points out of the repository from the root. Linux
        # checks out the symlink, Git for Windows a text file with the target's path; both must report it
        for mode in ('false', 'true'):
            with self.subTest(**{'core.symlinks': mode}), tempfile.TemporaryDirectory() as folder:
                root = Path(folder) / 'repo'
                (root / 'docs').mkdir(parents=True)
                (root / 'README.md').write_text('# Home\n', encoding='utf-8')
                (root / 'docs/AGENTS.md').write_text('# Agents\n\nSee [the home page](../README.md) and [this page](#agents).\n', encoding='utf-8')
                git(root, 'init', '-q')
                git(root, 'add', 'README.md', 'docs/AGENTS.md')
                blob = git(root, 'hash-object', '-w', '--stdin', input=b'docs/AGENTS.md').stdout.decode().strip()
                git(root, 'update-index', '--add', '--cacheinfo', f'120000,{blob},CLAUDE.md')
                try: git(root, '-c', f'core.symlinks={mode}', 'checkout', '--', 'CLAUDE.md')
                except subprocess.CalledProcessError: self.skipTest('no symlinks here (Windows without Developer Mode)')
                if mode == 'true' and not (root / 'CLAUDE.md').is_symlink(): self.skipTest('git made no symlink here')
                self.assertEqual(broken_links(root), ['CLAUDE.md:3: ../README.md (no such file)'])
                (root / 'docs/AGENTS.md').write_text('# Agents\n\nSee `../README.md` and [this page](#agents).\n', encoding='utf-8')   # a code path, as the fix in AGENTS.md
                ANCHORS.clear()
                self.assertEqual(broken_links(root), [])


class GameNotes(unittest.TestCase):
    def test_every_profile_has_a_note_and_a_row(self):
        games = REPO / 'dm/games'
        profiles = sorted(d.name for d in games.iterdir() if (d / 'game.tsv').is_file())
        rows = set(re.findall(r'^\| \[[^\]]+\]\(([0-9A-F]{16})/README\.md\) \| `([0-9A-F]{16})`', (games / 'README.md').read_text(encoding='utf-8'), re.M))
        self.assertTrue(profiles)
        for g in profiles:
            self.assertTrue((games / g / 'README.md').is_file(), f'dm/games/{g} has no README.md (its game note)')
            if re.search(r'^program_of\t', (games / g / 'game.tsv').read_text(encoding='utf-8'), re.M): continue   # a program of an application, not a game of the library: the application's row covers it
            self.assertIn((g, g), rows, f'dm/games/{g} has no row in the games table of dm/games/README.md')
        for g, _ in rows:
            if dropped.dropped_title(g): continue   # PEANUTS: upstream's table keeps its Switch 2 rows; Peanuts does not carry those profiles
            self.assertIn(g, profiles, f'the games table lists {g}, which has no profile')


class SymptomIndex(unittest.TestCase):
    def test_index_is_current(self):
        self.assertEqual(docs_symptoms.OUT.read_text(encoding='utf-8'), docs_symptoms.index(), 'peanuts-docs/agents/symptoms.md is out of date: run dm/tools/docs_symptoms.py')


class PatchIndex(unittest.TestCase):
    def test_index_is_current(self):
        self.assertEqual(docs_patches.OUT.read_text(encoding='utf-8'), docs_patches.page(), 'peanuts-docs/agents/game-patches.md is out of date: run dm/tools/docs_patches.py')


class Gallery(unittest.TestCase):
    def test_gallery_is_current(self):
        self.assertEqual(docs_gallery.OUT.read_text(encoding='utf-8'), docs_gallery.readme(), 'peanuts-docs/reference/nxnative.md: the gallery is out of date: run dm/tools/docs_gallery.py')

    def test_plain_text_captions_and_no_remark(self):
        image, tid = docs_gallery.rows()[0][::3]
        with tempfile.TemporaryDirectory() as folder:
            table = Path(folder) / 'gallery.tsv'
            table.write_text(f'{image}\tA & B: "Adventure" <2>\t\t{tid}\n', encoding='utf-8')
            with patch.object(docs_gallery, 'TABLE', table):
                text = docs_gallery.gallery()
                self.assertIn('alt="A &amp; B: &quot;Adventure&quot; &lt;2&gt;"', text)
                self.assertIn(f'<br><small><b><a href="{docs_gallery.UP}dm/games/{tid}/README.md">A &amp; B: &quot;Adventure&quot; &lt;2&gt;</a></b></small></td>', text)
            self.assertIn('Game</a></b><br>60 fps &amp; more</small></td>', docs_gallery.cell(image, 'Game', '60 fps & more', tid))

    def test_reversed_markers_fail_before_writing(self):
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder) / 'README.md'
            text = f'{docs_gallery.END}\nKeep this text\n{docs_gallery.BEGIN}\n'
            out.write_text(text, encoding='utf-8')
            with patch.object(docs_gallery, 'OUT', out), self.assertRaisesRegex(SystemExit, 'end marker must follow'):
                docs_gallery.readme()
            self.assertEqual(out.read_text(encoding='utf-8'), text)

    def test_concurrent_additions_merge_and_regenerate(self):
        games = docs_gallery.rows()[:5]
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            table, out = root / 'peanuts-docs/images/gallery.tsv', root / 'README.md'
            table.parent.mkdir(parents=True)
            (root / '.gitattributes').write_bytes((REPO / '.gitattributes').read_bytes())

            def git(*args, check=True):
                return subprocess.run(['git', '-c', 'user.name=seedds', '-c', 'user.email=seedds@users.noreply.github.com',
                                       '-c', 'commit.gpgSign=false', '-c', 'core.hooksPath=/dev/null', *args],
                                      cwd=root, check=check, capture_output=True, text=True, encoding='utf-8')

            def write(rows):
                table.write_text(''.join('\t'.join(row).rstrip('\t') + '\n' for row in rows), encoding='utf-8')
                out.write_text(f'Before\n{docs_gallery.BEGIN}\n{docs_gallery.END}\nAfter\n', encoding='utf-8')
                with patch.object(docs_gallery, 'TABLE', table), patch.object(docs_gallery, 'OUT', out):
                    out.write_text(docs_gallery.readme(), encoding='utf-8')
                git('add', '.')
                git('commit', '-m', 'Gallery fixture')

            git('init', '-b', 'base')
            write(games[:3])
            git('switch', '-c', 'ours')
            write(games[:4])
            git('switch', '-c', 'theirs', 'base')
            write(games[:3] + games[4:])
            self.assertEqual(git('merge', '--no-commit', '--no-ff', 'ours', check=False).returncode, 1)
            self.assertIn('<<<<<<<', out.read_text(encoding='utf-8'))
            self.assertEqual(git('diff', '--name-only', '--diff-filter=U').stdout.strip(), 'README.md')
            with patch.object(docs_gallery, 'TABLE', table), patch.object(docs_gallery, 'OUT', out):
                self.assertCountEqual(docs_gallery.rows(), games)
                text = docs_gallery.readme()
            self.assertNotIn('<<<<<<<', text)
            self.assertTrue(text.startswith(f'Before\n{docs_gallery.BEGIN}\n'))
            self.assertTrue(text.endswith(f'\n{docs_gallery.END}\nAfter\n'))
            self.assertEqual(text.count('<img '), len(games))

    def test_union_merge_rejects_conflicting_game_rows(self):
        first, second = docs_gallery.rows()[:2]
        # Concurrent caption/screenshot and remark edits must require a manual resolution even when the names differ.
        for field, changes in (('image', {1: 'Corrected caption'}), ('name', {0: second[0]}),
                               ('title ID', {0: second[0], 1: 'Corrected caption'})):
            with self.subTest(field=field), tempfile.TemporaryDirectory() as folder:
                base = list(first)
                ours, theirs = base.copy(), base.copy()
                for i, value in changes.items(): ours[i] = value
                theirs[2] = 'controller only'
                paths = [Path(folder) / f'{side}.tsv' for side in ('ours', 'base', 'theirs')]
                for path, row in zip(paths, (ours, base, theirs)): path.write_text('\t'.join(row) + '\n', encoding='utf-8')
                result = subprocess.run(['git', 'merge-file', '--union', '-p', *map(str, paths)], check=True, capture_output=True, text=True, encoding='utf-8')
                merged = Path(folder) / 'merged.tsv'
                merged.write_text(result.stdout, encoding='utf-8')
                with patch.object(docs_gallery, 'TABLE', merged), self.assertRaisesRegex(SystemExit, f'duplicate {field}'):
                    docs_gallery.readme()


DOCS = 'peanuts-docs'
SECTIONS = {'players', 'multiplayer', 'development', 'reference', 'agents', 'project', 'images'}   # peanuts-docs/STYLE.md, "Where a page goes"
DOCS_TOP = {'README.md', 'STYLE.md'}
ROOT_DOCS = {'README.md', 'CONTRIBUTING.md', 'AGENTS.md', 'CLAUDE.md', 'PEANUTS.md'}
# Markdown outside peanuts-docs that stays beside the code it describes, each with its reason
BESIDE = {
    'android/NOTICE.md': 'the licence notices of the code the APK ships',
    'android/app/src/peanuts/BRANDING.md': "the rebrand's plan, kept as it was",
    'android/app/src/peanuts/HOOKS.md': "the rebrand's hooks, kept as they were",
    'android/app/src/main/java/dev/peanuts/settings/HOOKS.md': 'notes on the code beside them',
    'android/app/src/main/java/dev/peanuts/ui/HOOKS.md': 'notes on the code beside them',
    'dm/peanuts/import/HOOKS.md': 'notes on the code beside them',
    'docs/guides/experimental-games.md': 'the experimental games page the wiki and the release notes point at, kept at its published path',
    'dm/peanuts/rt/PORT.md': "the companion runtime port's notes, beside its code",
    'dm/gfx/nvn_metal_mapping.md': "the Metal backend's notes, beside its code",
}
# The old paths installed apps open (peanuts-docs/STYLE.md, "Paths installed apps open"): each stays as one line linking the moved page
STUBS = {'peanuts/docs/FAQ.md': 'peanuts-docs/players/faq/README.md'}


def tracked(root=REPO, *paths):
    return [p for p in git(root, 'ls-files', '-z', '--', *paths).stdout.decode('utf-8', 'surrogateescape').split('\0') if p]


def doc_outside(rel):   # a Markdown file that may live outside peanuts-docs
    name = rel.rsplit('/', 1)[-1]
    return (rel in ROOT_DOCS or name == 'README.md' or re.match(r'(LICEN[CS]E|NOTICE|COPYING)\b', name)
            or rel.startswith(('.github/', 'peanuts/tests/fixtures/', 'android/app/src/jvmtest/')) or rel in BESIDE or rel in STUBS)


def reached(root=REPO):   # the pages of peanuts-docs that its README.md reaches through links, a folder's link counting as its README.md
    docs, symlinks = root / DOCS, git_symlinks(root)
    seen, todo = set(), [docs / 'README.md']
    while todo:
        p = todo.pop()
        if p in seen or not p.is_file(): continue
        seen.add(p)
        for _, t in links(p, symlinks):
            f = t.partition('#')[0]
            if not f or re.match(r'[a-z][a-z0-9+.-]*:', t, re.I): continue
            d = Path(os.path.normpath(p.parent / unquote(f)))
            if d.is_dir(): d = d / 'README.md'
            if d.suffix == '.md' and docs in d.parents: todo.append(d)
    return seen


class Layout(unittest.TestCase):
    def test_peanuts_docs_holds_only_its_sections(self):
        top = {p.split('/')[1] for p in tracked(REPO, DOCS)}
        self.assertEqual(sorted(top - SECTIONS - DOCS_TOP), [], f'{DOCS}/ holds README.md, STYLE.md and the sections {sorted(SECTIONS)}: put the page'
                                                              ' into one of them (peanuts-docs/STYLE.md, "Where a page goes")')
        self.assertTrue(DOCS_TOP <= top and {'players', 'reference', 'agents'} <= top, top)

    def test_every_page_is_reached_from_the_index(self):
        seen = reached()
        lost = sorted(p.relative_to(REPO).as_posix() for p in md_files() if (REPO / DOCS) in p.parents and Path(os.path.normpath(p)) not in seen)
        self.assertEqual(lost, [], 'pages no index links: add each to its folder\'s README.md (peanuts-docs/STYLE.md, "Where a page goes")')

    def test_no_docs_outside(self):
        stray = sorted(p for p in tracked(REPO, '*.md') if not p.startswith(DOCS + '/') and not doc_outside(p)
                       and 'third_party' not in p.split('/') and not re.match(r'dm/games/[0-9A-Fa-f]{16}/', p))
        self.assertEqual(stray, [], 'docs outside peanuts-docs: move each into its section (peanuts-docs/STYLE.md), or, for notes that must stay beside'
                                    ' their code, add it to BESIDE with the reason')

    def test_the_rules_see_a_stray_page(self):
        self.assertFalse(doc_outside('android/NEW-PAGE.md'))
        self.assertFalse(doc_outside('dm/host/notes.md'))
        self.assertTrue(doc_outside('dm/host/README.md') and doc_outside('android/NOTICE.md') and doc_outside('LICENSE.md'))

    def test_old_paths_installed_apps_open_stay(self):
        for old, new in STUBS.items():
            text = (REPO / old).read_text(encoding='utf-8').strip()
            self.assertEqual(len(text.splitlines()), 1, f'{old}: one line that links {new}')
            targets = [Path(os.path.normpath((REPO / old).parent / t)) for _, t in links(REPO / old)]
            self.assertIn(REPO / new, targets, f'{old} must link {new}')
            self.assertTrue((REPO / new).is_file(), new)

    def test_the_apps_faq_link_opens_a_page_here(self):   # MainActivity.WIKI_URL, the Questions and answers row and button, on main
        src = (REPO / 'android/app/src/main/java/dev/nxnative/android/MainActivity.java').read_text(encoding='utf-8')
        m = re.search(r'WIKI_URL = "https://github\.com/igawa6/peanuts-native/(?:blob|tree)/main/([^"]+)"', src)
        assert m is not None, 'MainActivity.WIKI_URL is not a link to this repository on main'
        url = m.group(1)
        self.assertTrue((REPO / url).is_file() or (REPO / url / 'README.md').is_file(), f'MainActivity.WIKI_URL names {url}, which is not here')


class Length(unittest.TestCase):
    def test_entry_points_stay_short(self):
        words = lambda p: len(p.read_text(encoding='utf-8').split())
        self.assertLessEqual(words(REPO / 'AGENTS.md'), AGENTS_WORDS, 'AGENTS.md: put game facts in the game note, mechanisms in peanuts-docs/reference')
        for p in sorted((REPO / 'peanuts-docs/agents').glob('0*.md')):
            self.assertLessEqual(words(p), GUIDE_WORDS, f'{p.relative_to(REPO)}: put findings in peanuts-docs/reference or the game notes')

    def test_agents_states_no_game_count(self):   # a count there was edited by most commits that touched the file, and conflicted between pull requests; the games table is the count
        count = re.search(r'\b(\d+|(?:twenty|thirty|forty|fifty|sixty|seventy|eighty|ninety|one hundred)(?:-\w+)?)\s+(?:\w+\s+)?games\b', (REPO / 'AGENTS.md').read_text(encoding='utf-8'), re.I)
        self.assertIsNone(count, f'AGENTS.md: {count and count.group(0)!r}: say "the games in the games table" instead of a number')


# The tools that write the generated docs and tables, and the checks of them that pr_checks.sh runs. Python's default text encoding is the locale's (cp1252 on a
# Western Windows, UTF-8 on Linux CI) until Python 3.15, so each read and write names UTF-8, and each write LF (the files are kept byte for byte: .gitattributes)
TEXT_TOOLS = ('dm/tools/docs_patches.py', 'dm/tools/docs_symptoms.py', 'dm/tools/docs_gallery.py', 'dm/tools/env_switches.py', 'dm/tools/advanced_switches.py')
TEXT_TESTS = ('dm/tools/tests/test_docs.py', 'dm/tools/tests/test_env_switches.py', 'dm/tools/tests/test_advanced_settings.py')
CHECKS = (['dm/tools/docs_patches.py', '--check'], ['dm/tools/docs_symptoms.py', '--check'])   # the indexes this file checks; the slower checks are held by the first test


class TextEncoding(unittest.TestCase):
    def test_tools_name_their_encoding_and_line_ends(self):
        bad = []
        for rel in TEXT_TOOLS + TEXT_TESTS:
            for node in ast.walk(ast.parse((REPO / rel).read_text(encoding='utf-8'))):
                if not isinstance(node, ast.Call): continue
                name = node.func.attr if isinstance(node.func, ast.Attribute) else getattr(node.func, 'id', '')
                kw = {k.arg for k in node.keywords}
                pos = 0 if isinstance(node.func, ast.Attribute) else 1   # Path.open(mode) or open(file, mode)
                mode = next((k.value for k in node.keywords if k.arg == 'mode'), node.args[pos] if name == 'open' and len(node.args) > pos else None)
                binary = isinstance(mode, ast.Constant) and 'b' in str(mode.value)
                text = any(k.arg in ('text', 'universal_newlines') and not (isinstance(k.value, ast.Constant) and k.value.value is False) for k in node.keywords)
                if (name in ('read_text', 'write_text') or name == 'open' and not binary or text) and 'encoding' not in kw:
                    bad.append(f'{rel}:{node.lineno}: {name}() without encoding=')
                if name == 'write_text' and rel in TEXT_TOOLS and 'newline' not in kw:
                    bad.append(f"{rel}:{node.lineno}: write_text() without newline='\\n'")
        self.assertEqual(bad, [], '\n'.join(bad))

    def test_checks_give_the_same_verdict_without_utf8(self):
        # the locale's encoding as on Windows: cp1252 there, ASCII on Linux (the C locale, neither coerced to UTF-8 nor in UTF-8 mode)
        env = {**os.environ, 'PYTHONUTF8': '0', 'PYTHONCOERCECLOCALE': '0', 'LC_ALL': 'C', 'PYTHONIOENCODING': 'utf-8'}
        for args in CHECKS:
            with self.subTest(args[0]):
                r = subprocess.run([sys.executable, '-X', 'utf8=0', *args], cwd=REPO, env=env, capture_output=True)
                if r.returncode == 0: continue
                u = subprocess.run([sys.executable, '-X', 'utf8', *args], cwd=REPO, capture_output=True)   # failing in UTF-8 too is the check's own verdict
                self.assertNotEqual(u.returncode, 0, f'{" ".join(args)} fails only outside UTF-8:\n' + (r.stdout + r.stderr).decode('utf-8', 'replace')[-1500:])


if __name__ == '__main__':
    unittest.main()
