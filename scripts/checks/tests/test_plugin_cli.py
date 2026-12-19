"""S3.1 acceptance through the installed bbt-check command, not plugin internals."""

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
PLUGIN = HERE.parent / 'plugin.json'
ASYNC_HEADER = 'bbt/coroutine/syntax/Async.hpp'
SYNTAX_HEADER = 'bbt/coroutine/syntax/SyntaxMacro.hpp'
HOOK_HEADER = 'bbt/coroutine/detail/Hook.hpp'
COROUTINE_HEADER = 'bbt/coroutine/detail/Coroutine.hpp'
# A07 may be a coverage code rather than a selectable rule ID.
A_FINDING_IDS = {f'A{i:02}' for i in range(1, 7)}
WARNINGS = {'A03', 'A06', 'B01'}
HAN = re.compile(r'[\u3400-\u9fff]')


def same_file(value, relative):
    return isinstance(value, str) and (value == relative or value.endswith('/' + relative))


def has_location(evidence, file, line):
    """Accept structured sites or file:line references; don't pin private fact keys."""
    if isinstance(evidence, dict):
        if any(same_file(evidence.get(key), file) for key in ('file', 'path')):
            if type(evidence.get('line')) is int and evidence['line'] == line:
                return True
        return any(has_location(value, file, line) for value in evidence.values())
    if isinstance(evidence, list):
        return any(has_location(item, file, line) for item in evidence)
    if isinstance(evidence, str):
        return bool(re.search(r'(?:^|[^\w.\-/]|/)' + re.escape(file)
                              + rf':{line}(?!\d)', evidence))
    return False


def finding_location(row):
    return row['id'], row['file'], row['line'], row['severity']


def site_line(source, label):
    lines = [n for n, line in enumerate(source.splitlines(), 1)
             if line.rstrip().endswith(f'// site:{label}')]
    if len(lines) != 1:
        raise AssertionError(f'expected one site:{label}, got lines {lines}')
    return lines[0]


def boost_include_args():
    boost_root = os.environ.get('BOOST_ROOT')
    if not boost_root:
        return []
    inc = Path(boost_root).resolve() / 'include'
    return ['-isystem', str(inc)] if inc.is_dir() else []


class Project:
    def __init__(self, root, fixture):
        self.root = root
        shutil.copytree(HERE / 'fixtures' / fixture, root)
        shutil.copytree(REPO / 'bbt', root / 'bbt')
        self.tus = tuple(path.name for path in sorted(root.glob('*.cc')))
        if not self.tus:
            raise AssertionError(f'no translation units in {fixture}')
        compiler = shutil.which('c++')
        if not compiler:
            raise RuntimeError('c++ must be on PATH for the acceptance CDB')
        boost_args = boost_include_args()
        self.commands = [dict(directory=str(root), file=str(root / tu),
                              arguments=[str(Path(compiler).absolute()), '-std=c++17',
                                         '-I', str(root), '-fsyntax-only', *boost_args,
                                         str(root / tu)])
                         for tu in self.tus]
        self.write_cdb(self.commands)

    def write_cdb(self, commands):
        (self.root / 'compile_commands.json').write_text(json.dumps(commands), encoding='utf-8')

    def read(self, file):
        return (self.root / file).read_text(encoding='utf-8')

    def line(self, file, label):
        return site_line(self.read(file), label)

    def replace(self, file, old, new):
        text = self.read(file)
        if text.count(old) != 1:
            raise AssertionError(f'{file}: expected one edit target: {old!r}')
        (self.root / file).write_text(text.replace(old, new), encoding='utf-8')


class Oracle(unittest.TestCase):
    def assert_findings(self, project, report, *expected):
        sites = [(rule, file, project.line(file, label),
                  'warning' if rule in WARNINGS else 'error') for rule, file, label in expected]
        rows = report['findings']
        self.assertCountEqual([finding_location(row) for row in rows], sites, rows)
        for row in rows:
            for field in ('key', 'fingerprint', 'symbol', 'message'):
                self.assertTrue(row[field].strip(), row)
            self.assertIsInstance(row['facts'], dict)
            self.assertTrue(row['facts'], row)
            if row['severity'] == 'error':
                self.assertTrue(row['contract_ref'].strip(), row)

        return {(rule, file, label): next(row for row in rows if finding_location(row) == site)
                for (rule, file, label), site in zip(expected, sites)}

    def assert_evidence(self, row, file, line):
        self.assertTrue(has_location(row['facts'], file, line)
                        or has_location(row.get('contract_ref'), file, line),
                        f'missing evidence {file}:{line}: {row}')

    def assert_a07(self, report, file, line):
        self.assertEqual(len(report['gaps']), 1, report['gaps'])
        gap, = report['gaps']
        self.assertIn('A07', (gap.get('code'), gap.get('id')), gap)
        self.assertEqual((gap['file'], gap['line']), (file, line), gap)
        self.assertTrue(gap['reason'].strip(), gap)


class OracleSelfTest(Oracle):
    def test_location_evidence_is_not_just_a_callee_name(self):
        self.assertTrue(has_location({'proof': [{'path': '/tmp/api.hpp', 'line': 5}]}, 'api.hpp', 5))
        self.assertTrue(has_location('declaration at api.hpp:5:12', 'api.hpp', 5))
        for bad in ('Fetch', 'api.hpp:50', 'other-api.hpp:5', {'file': 'api.hpp', 'line': 4}):
            with self.subTest(bad=bad):
                self.assertFalse(has_location(bad, 'api.hpp', 5))

    def test_gap_identity_location_and_multiplicity(self):
        gap = dict(file='main.cc', line=7, reason='indirect call')
        for field in ('code', 'id'):
            self.assert_a07({'gaps': [dict(gap, **{field: 'A07'})]}, 'main.cc', 7)
        for bad in ([], [gap], [dict(gap, code='A07', line=8)], [dict(gap, code='A07')] * 2):
            with self.assertRaises(AssertionError):
                self.assert_a07({'gaps': bad}, 'main.cc', 7)

    def test_project_and_oracle_reject_missing_duplicate_and_shifted_findings(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve() / 'scan'
        project = Project(root, 'mixed')
        copied = root / ASYNC_HEADER
        self.assertFalse(copied.is_symlink())
        self.assertEqual(copied.read_bytes(), (REPO / ASYNC_HEADER).read_bytes())
        command, = json.loads((root / 'compile_commands.json').read_text(encoding='utf-8'))
        self.assertEqual(Path(command['file']), root / 'main.cc')
        self.assertTrue(Path(command['arguments'][0]).is_absolute())
        self.assertEqual(command['arguments'][2:5], ['-I', str(root), '-fsyntax-only'])
        line = project.line('main.cc', 'read-call')
        row = dict(id='A02', file='main.cc', line=line, severity='error', key='design.example',
                   fingerprint='sample', symbol='Fetch', message='example',
                   facts={'call': 'main.cc:' + str(line)}, contract_ref='example')
        expected = ('A02', 'main.cc', 'read-call')
        self.assert_findings(project, {'findings': [row]}, expected)
        for bad in ([], [row, row], [dict(row, line=line + 1)], [dict(row, facts={})]):
            with self.assertRaises(AssertionError):
                self.assert_findings(project, {'findings': bad}, expected)


class PluginAcceptance(Oracle):
    @classmethod
    def setUpClass(cls):
        cli = Path(os.environ.get('BBT_CHECK', ''))
        missing = []
        if not cli.is_absolute() or not cli.is_file():
            missing.append('set BBT_CHECK to the absolute path of a trusted bbt_check.py')
        if not PLUGIN.is_file():
            missing.append(f'candidate manifest not present: {PLUGIN}')
        if not shutil.which('clangd'):
            missing.append('clangd not on PATH')
        if missing:
            raise RuntimeError('acceptance prerequisites missing: ' + '; '.join(missing))
        cls.cli = cli.resolve(strict=True)
        cls.manifest = json.loads(PLUGIN.read_text(encoding='utf-8'))

    def project(self, name):
        self.work = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        return Project(self.work / 'scan', name)

    def invoke(self, project, exit_code, checks=(), *, plugin=PLUGIN,
               lang=None, gap=False, parsed=None):
        cmd = [sys.executable, '-IB', str(self.cli), '--root', str(project.root)]
        for tu in project.tus:
            cmd += ['--tu', tu]
        if plugin is not None:
            cmd += ['--plugin', str(plugin)]
        cmd += ['--format', 'json']
        if lang is not None:
            cmd += ['--lang', lang]
        for check in checks:
            cmd += ['--check', check]
        result = subprocess.run(cmd, cwd=self.work, capture_output=True, text=True,
                                encoding='utf-8', timeout=60, check=False)
        context = f'{cmd!r}\nexit {result.returncode}\n{result.stdout}\n{result.stderr}'
        self.assertEqual(result.returncode, exit_code, context)
        try:
            report = json.loads(result.stdout)
        except json.JSONDecodeError:
            self.fail('expected one JSON report on stdout:\n' + context)
        self.assertEqual(report['exit'], exit_code, context)
        self.assertCountEqual(report['targets'], project.tus, context)
        self.assertCountEqual(report['parsed'], project.tus if parsed is None else parsed, context)
        self.assertEqual(bool(report['gaps']), gap, context)
        if plugin == PLUGIN and not gap:
            package, = [pkg for pkg in report['packages'] if pkg['package'] == self.manifest['package']]
            for key in ('api', 'version', 'contract'):
                self.assertEqual(package[key], self.manifest[key])
        if checks and not gap:
            self.assertCountEqual(report['checks'], checks, context)
        return report

    def test_mixed_rule_union_shared_ast_and_independent_repairs(self):
        project = self.project('mixed')
        b01 = ('B01', 'main.cc', 'use')
        a02 = ('A02', 'main.cc', 'read-call')
        generic = self.invoke(project, 0, ('B01',), plugin=None)
        coroutine = self.invoke(project, 1, ('A02',))
        combined = self.invoke(project, 1)
        self.assertLessEqual({'B01', *A_FINDING_IDS}, set(combined['checks']))
        self.assert_findings(project, generic, b01)
        self.assert_findings(project, coroutine, a02)
        rows = self.assert_findings(project, combined, b01, a02)
        self.assertCountEqual(combined['findings'], generic['findings'] + coroutine['findings'])
        self.assert_evidence(rows[a02], 'main.cc', project.line('main.cc', 'fetch-decl'))
        for fact, label in (('borrow', 'borrow'), ('change', 'change'), ('use', 'use')):
            self.assertEqual(rows[b01]['facts'][fact]['line'], project.line('main.cc', label))
        for report in (generic, coroutine, combined):
            self.assertEqual(report['metrics']['tu_ast'], 1, report['metrics'])
        self.assertEqual(combined['metrics']['processes'], generic['metrics']['processes'])

        project.replace('main.cc', 'int& old', 'int old')
        repaired_b01 = self.invoke(project, 1)
        self.assert_findings(project, repaired_b01, a02)
        self.assertEqual(repaired_b01['findings'], coroutine['findings'])
        project.replace('main.cc', 'int old', 'int& old')
        project.replace('main.cc', 'return Fetch()', 'return bbt_co_await Fetch()')
        repaired_a02 = self.invoke(project, 0)
        self.assert_findings(project, repaired_a02, b01)
        self.assertEqual(repaired_a02['findings'], generic['findings'])

    def test_cross_tu_chain_and_recursion_repair(self):
        project = self.project('chain')
        entry = ('A02', 'main.cc', 'entry-call')
        report = self.invoke(project, 1)
        hits = self.assert_findings(project, report, entry,
                                   ('A01', 'main.cc', 'hop-def'), ('A02', 'main.cc', 'hop-call'),
                                   ('A01', 'main.cc', 'left-def'), ('A02', 'main.cc', 'left-call'),
                                   ('A01', 'peer.cc', 'right-def'), ('A02', 'peer.cc', 'cycle-call'),
                                   ('A02', 'peer.cc', 'source-call'))
        for file, label in (('main.cc', 'hop-call'), ('main.cc', 'left-call'),
                            ('peer.cc', 'source-call'), ('api.hpp', 'source-decl')):
            self.assert_evidence(hits[entry], file, project.line(file, label))
        self.assertFalse(has_location(hits[entry]['facts'], 'peer.cc',
                                      project.line('peer.cc', 'cycle-call')), hits[entry])
        self.assertEqual(report['metrics']['tu_ast'], 2)

        for symbol in ('Hop', 'Left', 'Right'):
            definition = 'peer.cc' if symbol == 'Right' else 'main.cc'
            for file in ('api.hpp', definition):
                project.replace(file, f'int {symbol}(', f'bbt_co_async int {symbol}(')
        for file, prefix, callee in (('main.cc', 'return ', 'Left'),
                                     ('main.cc', 'return ', 'Right'),
                                     ('main.cc', '(void)', 'Hop'),
                                     ('peer.cc', 'return ', 'Left'),
                                     ('peer.cc', 'return ', 'ChainSource')):
            project.replace(file, prefix + callee, f'{prefix}bbt_co_await {callee}')
        self.assert_findings(project, self.invoke(project, 0))

    def test_marker_pairing_overloads_and_declaration_consistency(self):
        project = self.project('markers')
        mismatch = ('A04', 'main.cc', 'mismatch-def')
        hits = self.assert_findings(project, self.invoke(project, 1), mismatch,
                                   ('A06', 'main.cc', 'stale-def'), ('A01', 'main.cc', 'wrong-def'),
                                   ('A03', 'main.cc', 'wrong-call'), ('A02', 'main.cc', 'comment-call'),
                                   ('A02', 'main.cc', 'inner-call'))
        self.assert_evidence(hits[mismatch], 'api.hpp', project.line('api.hpp', 'mismatch-decl'))
        self.assert_evidence(hits[('A02', 'main.cc', 'inner-call')],
                             'api.hpp', project.line('api.hpp', 'fetch-decl'))
        self.assert_findings(project, self.invoke(project, 0, ('A03', 'A06')),
                             ('A03', 'main.cc', 'wrong-call'), ('A06', 'main.cc', 'stale-def'))

    def test_entry_callback_virtual_bind_capture_and_real_sleep(self):
        project = self.project('boundaries')
        override = ('A05', 'main.cc', 'override-def')
        virtual = ('A02', 'main.cc', 'virtual-call')
        sleep = ('A02', 'main.cc', 'sleep-call')
        hits = self.assert_findings(project, self.invoke(project, 1), override, virtual, sleep,
                                   ('A01', 'main.cc', 'callback-def'), ('A02', 'main.cc', 'callback-call'),
                                   ('A01', 'main.cc', 'capture-def'), ('A02', 'main.cc', 'capture-call'),
                                   ('A01', 'main.cc', 'bind-def'), ('A02', 'main.cc', 'bind-call'))
        for hit, label in ((override, 'sync-interface'), (virtual, 'async-interface')):
            self.assert_evidence(hits[hit], 'main.cc', project.line('main.cc', label))
        sleep_sites = []
        for file, pattern in ((COROUTINE_HEADER, r'\b(?:int|auto) CoSleepMs\('),
                              (HOOK_HEADER, r'\b(?:int|auto) Hook_Sleep\('),
                              (SYNTAX_HEADER, r'^#\s*define\s+bbtco_sleep\(')):
            sleep_sites.extend((file, n) for n, line in enumerate(project.read(file).splitlines(), 1)
                               if re.search(pattern, line))
        self.assertTrue(any(has_location(hits[sleep][key], file, line)
                            for file, line in sleep_sites for key in ('facts', 'contract_ref')),
                        f'expected real sleep contract at {sleep_sites}: {hits[sleep]}')

    def test_unknown_pointer_exit_two_preserves_known_error(self):
        project = self.project('unknown')
        known = ('A02', 'main.cc', 'known-call')
        report = self.invoke(project, 2, gap=True)
        self.assert_findings(project, report, known)
        self.assert_a07(report, 'main.cc', project.line('main.cc', 'unknown-call'))

    def test_missing_cdb_entry_retains_findings_from_parsed_tu(self):
        project = self.project('unknown')
        (project.root / 'missing.cc').write_text('int Other() { return 1; }\n', encoding='utf-8')
        project.tus += ('missing.cc',)
        report = self.invoke(project, 2, ('A02',), gap=True, parsed=('main.cc',))
        self.assert_findings(project, report, ('A02', 'main.cc', 'known-call'))
        self.assertTrue(any(row['file'] == 'missing.cc' and row['reason'].strip()
                            for row in report['gaps']), report['gaps'])

    def test_bilingual_findings_and_guidance_keep_same_identity(self):
        project = self.project('mixed')
        target = ('A02', 'main.cc', 'read-call')
        en = self.invoke(project, 1, ('A02',))
        zh = self.invoke(project, 1, ('A02',), lang='zh')
        left = self.assert_findings(project, en, target)[target]
        right = self.assert_findings(project, zh, target)[target]
        for field in ('id', 'key', 'file', 'line', 'fingerprint', 'severity'):
            self.assertEqual(left[field], right[field])
        self.assertNotRegex(left['message'], HAN)
        self.assertRegex(right['message'], HAN)
        for report, chinese in ((en, False), (zh, True)):
            self.assertEqual(set(report['guidance']), {left['key']})
            guide = report['guidance'][left['key']]
            self.assertTrue(guide['solutions'])
            text = [guide['title'], guide['why'], *(item['advice'] for item in guide['solutions'])]
            for field in ('bad_example', 'caveats'):
                self.assertTrue(guide[field].strip(), guide)
            for item in guide['solutions']:
                self.assertTrue(item['intent'].strip() and item['example'].strip(), guide)
            self.assertTrue(all(value.strip() for value in text), guide)
            self.assertEqual(bool(HAN.search(' '.join(text))), chinese, guide)

    def test_missing_package_and_real_contract_header_drift_fail_closed(self):
        project = self.project('mixed')
        checks = ('B01', 'A02')
        b01 = ('B01', 'main.cc', 'use')
        baseline = self.invoke(project, 1, checks)
        expected = self.assert_findings(project, baseline, b01, ('A02', 'main.cc', 'read-call'))[b01]
        missing = self.work / 'missing' / 'plugin.json'
        headers = self.manifest['headers']
        self.assertTrue(headers, self.manifest)
        header = ASYNC_HEADER if ASYNC_HEADER in headers else sorted(headers)[0]
        path = project.root / header
        self.assertTrue(path.is_file() and path.resolve().is_relative_to(project.root / 'bbt'), header)
        for plugin, token in ((missing, str(missing)), (PLUGIN, header)):
            with self.subTest(plugin=plugin):
                if plugin == PLUGIN:
                    # Semantics-preserving drift; do not change the installed manifest's digest.
                    with path.open('ab') as out:
                        out.write(b'\n// QA: installed header drift\n')
                report = self.invoke(project, 2, checks, plugin=plugin, gap=True)
                self.assert_findings(project, report, b01)
                self.assertEqual(report['findings'], [expected])
                self.assertTrue(any(row['code'] == 'PLUGIN' and token in row['reason']
                                    for row in report['gaps']), report['gaps'])


if __name__ == '__main__':
    unittest.main()
