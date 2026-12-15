"""S3.1 review regressions through the public bbt-check CLI."""

import test_plugin_cli as cli


TU = 'main.cc'


class ReviewAcceptance(cli.Oracle):
    @classmethod
    def setUpClass(cls):
        cli.PluginAcceptance.setUpClass()

    def scan(self, fixture):
        runner = cli.PluginAcceptance()
        self.addCleanup(runner.doCleanups)
        return runner, runner.project(f'review/{fixture}')

    def test_await_marks_read_but_not_its_receiver_call(self):
        runner, project = self.scan('receiver')
        report = runner.invoke(project, 1, ('A02',))
        hit = ('A02', TU, 'receiver-call')
        rows = self.assert_findings(project, report, hit)
        # Get and Read share a line; the evidence must identify Get.
        self.assert_evidence(rows[hit], TU, project.line(TU, 'get-decl'))

    def test_constructor_initializer_is_part_of_caller(self):
        runner, project = self.scan('constructor')
        report = runner.invoke(project, 1, ('A01', 'A02'))
        rows = self.assert_findings(project, report, ('A01', TU, 'ctor-def'),
                                    ('A02', TU, 'fetch-call'))
        for row in rows.values():
            self.assert_evidence(row, TU, project.line(TU, 'fetch-decl'))

    def test_const_native_guard_across_suspend(self):
        runner, project = self.scan('const_guard')
        report = runner.invoke(project, 0, ('C01',))
        self.assert_warning(project, report, 'C01', 'suspend', 'guard')

    def test_tls_address_from_local_header_across_suspend(self):
        runner, project = self.scan('tls')
        report = runner.invoke(project, 0, ('C02',))
        self.assert_warning(project, report, 'C02', 'tls-use', 'tls-borrow', 'suspend')

    def test_transitive_include_order_preserves_suspend_contract(self):
        runner, project = self.scan('includes')
        checks = ('A02',)
        with self.subTest(awaited=True):
            self.assert_findings(project, runner.invoke(project, 0, checks))
        with self.subTest(awaited=False):
            project.replace(TU, 'bbt_co_await Fetch()', 'Fetch()')
            report = runner.invoke(project, 1, checks)
            hit = ('A02', TU, 'fetch-call')
            rows = self.assert_findings(project, report, hit)
            self.assert_evidence(rows[hit], 'a.hpp', project.line('a.hpp', 'fetch-decl'))

    def assert_warning(self, project, report, rule, site, *evidence):
        expected = (rule, TU, project.line(TU, site), 'warning')
        rows = report['findings']
        self.assertCountEqual([cli.finding_location(row) for row in rows], [expected], rows)
        row, = rows
        for label in evidence:
            self.assert_evidence(row, TU, project.line(TU, label))
