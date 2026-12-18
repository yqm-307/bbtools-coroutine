"""P6 §8.4 safety contracts, exercised through the public bbt-check CLI."""

from pathlib import Path
import subprocess
import tempfile
import unittest

import test_plugin_cli as cli


FIXTURE = 'safety'
TU = 'main.cc'
# Each label after the finding is an independent source site required in evidence.
CASES = {
    'C01': {
        'held-sleep': ('sleep-lock',),
        'held-yield': ('yield-lock',),
        'held-unmarked': ('unmarked-lock', 'suspend-decl'),
    },
    'C02': {
        'tls-address-use': ('tls-address', 'tls-unmarked'),
        'tls-reference-use': ('tls-reference', 'tls-awaited'),
    },
    'C03': {
        'capture-submit': ('capture-owner',),
        'implicit-submit': ('implicit-owner',),
        'view-submit': ('view-owner', 'view-borrow'),
        'ref-submit': ('ref-owner',),
        'cref-submit': ('cref-owner', 'cref-bind'),
    },
    'C04': {
        'fire-second': ('run-first-decl', 'run-first'),
        'run-second': ('fire-first-decl', 'fire-first'),
    },
}


class SafetyFixtureSyntax(unittest.TestCase):
    def test_real_headers_syntax_only(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve() / 'scan'
        project = cli.Project(root, FIXTURE)
        self.assertEqual(project.tus, (TU,))
        for cases in CASES.values():
            for site, evidence in cases.items():
                for label in (site, *evidence):
                    project.line(TU, label)
        for entry in project.commands:
            command = entry['arguments']
            if not isinstance(command, list) or '-fsyntax-only' not in command:
                self.fail(f'expected a syntax-only CDB command, got {command!r}')
            result = subprocess.run(command, cwd=root,
                                    capture_output=True, text=True, timeout=60, check=False)
            self.assertEqual(result.returncode, 0,
                             f'{command!r}\n{result.stdout}\n{result.stderr}')


class SafetyAcceptance(cli.Oracle):
    @classmethod
    def setUpClass(cls):
        cli.PluginAcceptance.setUpClass()

    def assert_safety_findings(self, project, report, checks):
        expected = {(rule, TU, project.line(TU, site), 'warning'): evidence
                    for rule in checks for site, evidence in CASES[rule].items()}
        rows = report['findings']
        self.assertCountEqual([cli.finding_location(row) for row in rows], expected.keys(), rows)
        for row in rows:
            for field in ('key', 'fingerprint', 'symbol', 'message'):
                self.assertTrue(row[field].strip(), row)
            self.assertIsInstance(row['facts'], dict)
            self.assertTrue(row['facts'], row)
            for label in expected[cli.finding_location(row)]:
                self.assert_evidence(row, TU, project.line(TU, label))

    def test_warning_sites_evidence_and_single_check_selection(self):
        # Reuse the runner without inheriting the A/B acceptance test methods.
        runner = cli.PluginAcceptance()
        self.addCleanup(runner.doCleanups)
        project = runner.project(FIXTURE)
        checks = tuple(CASES)
        selected = {}
        for rule in checks:
            with self.subTest(rule=rule):
                single = runner.invoke(project, 0, (rule,))
                self.assert_safety_findings(project, single, (rule,))
                selected[rule] = single['findings']
        with self.subTest(checks=checks):
            combined = runner.invoke(project, 0, checks)
            self.assert_safety_findings(project, combined, checks)
            self.assertEqual(combined['metrics']['tu_ast'], 1, combined['metrics'])
            for rule, findings in selected.items():
                self.assertCountEqual(findings,
                                      [row for row in combined['findings'] if row['id'] == rule])

    def test_c01_unknown_overload_keeps_proven_warnings(self):
        runner = cli.PluginAcceptance()
        self.addCleanup(runner.doCleanups)
        project = runner.project(FIXTURE)
        # Leave only the declaration of the double overload in this copy.
        project.replace(TU, 'void Suspend(double) {}\n\n', '')
        checks = ('C01',)
        report = runner.invoke(project, 2, checks, gap=True)
        self.assertCountEqual(report['checks'], checks)
        self.assert_a07(report, TU, project.line(TU, 'held-sync-overload'))
        self.assert_safety_findings(project, report, checks)

    def test_sync_factory_header_drift_fails_closed(self):
        runner = cli.PluginAcceptance()
        self.addCleanup(runner.doCleanups)
        project = runner.project(FIXTURE)
        drifted = 'bbt/coroutine/sync/CoMutex.hpp'
        with (project.root / drifted).open('ab') as out:
            out.write(b'\n// QA: factory header drift\n')
        report = runner.invoke(project, 2, ('C01',), parsed=[], gap=True)
        self.assertTrue(any(row['code'] == 'PLUGIN' and drifted in row['reason']
                            for row in report['gaps']), report['gaps'])
