"""Stage 1C domain contracts through the trusted bbt-check CLI and real headers."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest

import test_plugin_cli as cli


MARKER = 'bbt/coroutine/object/CoRuntimeOnly.hpp'
TU = 'main.cc'
RULES = ('D01', 'D02', 'D03', 'D04', 'D05', 'D06')
IN_REPO_ONLY = os.environ.get('BBT_CHECK_IN_REPO_ONLY') == '1'
PRELUDE = '''\
#include <bbt/coroutine/object/CoRuntimeOnly.hpp>
using namespace bbt::coroutine;
struct Only : CoRuntimeOnly {
    Only() {}
    ~Only() {}
    int Get() const { return 1; }
    static int Count() { return 2; }
};
'''
LEGAL = '''\
#include <bbt/coroutine/coroutine.hpp>
static int Right(int n);
static int Left(int n) { return n ? Right(n - 1) : Only{}.Get(); }
static int Right(int n) { return n ? Left(n - 1) : 0; }
struct Value { int number; };
int bbtco_main() {
    Only local;
    Value value{local.Get() + Left(2)};
    auto task = bbt_co_bind([](Only* object, int number) { return object->Get() + number; },
                            &local, value.number);
    return bbt_co_await std::move(task).Run();
}
int bbtco_main_host_hook(HostHookContext& ctx) {
    ctx.OnMainTaskDone([value = Value{1}] { (void)value.number; });
    return 0;
}
void setup_runtime() {}
BBTCO_MAIN_WITH_SETUP_AND_HOST_HOOK()
'''

VIOLATIONS = {
    'D01': '''\
        #include <bbt/coroutine/coroutine.hpp>
        struct Derived : Only {};
        int main() {
            Only value; // site:ctor
            return 0;
        }
        bbt_co_native_only void Destroy(void* address) {
            static_cast<Only*>(address)->~Only(); // site:dtor
        }
        bbt_co_native_only int Read(void* address) {
            return static_cast<Only*>(address)->Get(); // site:getter
        }
        bbt_co_native_only int StaticCall() {
            return Only::Count(); // site:static
        }
        bbt_co_native_only void MakeDerived() {
            Derived value; // site:derived
        }
        static void ConstructHelper() { Only value; } /* proof:ctor */
        static void DestroyHelper(void* p) { static_cast<Only*>(p)->~Only(); } /* proof:dtor */
        static int ReadHelper(void* p) { return static_cast<Only*>(p)->Get(); } /* proof:getter */
        static int StaticHelper() { return Only::Count(); } /* proof:static */
        static void DerivedHelper() { Derived value; } /* proof:derived */
        bbt_co_native_only void ConstructViaHelper() {
            ConstructHelper(); // site:ctor-helper
        }
        bbt_co_native_only void DestroyViaHelper(void* p) {
            DestroyHelper(p); // site:dtor-helper
        }
        bbt_co_native_only int ReadViaHelper(void* p) {
            return ReadHelper(p); // site:getter-helper
        }
        bbt_co_native_only int StaticViaHelper() {
            return StaticHelper(); // site:static-helper
        }
        bbt_co_native_only void DerivedViaHelper() {
            DerivedHelper(); // site:derived-helper
        }
        bbt_co_native_only void Native() {}
        bbt_co_domain_only void InCoroutine() {
            Native(); // site:native-call
        }
        bbt_co_native_only void Submit() {
            bbtco [value = Only{}] { (void)&value; }; // site:capture-init
        }
    ''',
    'D02': '''\
        bbt_co_domain_only void Contract();
        bbt_co_native_only void Contract() {} // site:mismatch
        int Exported() { return Only{}.Get(); } // site:inferred
    ''',
    'D03': '''\
        struct Base { virtual void Visit() {} };
        struct Derived : Only, Base {
            bbt_co_native_only void Escape() {} // site:member
            void Visit() override {} // site:override
        };
        bbt_co_domain_only void Upcast(Derived& value) {
            Base& view = value; // site:upcast
            (void)view;
        }
    ''',
    'D04': '''\
        Only Value(); // site:return-value
        void Input(std::shared_ptr<Only> value); // site:take-shared
        struct PublicApi {
            std::shared_ptr<Only> Read(); // site:return-shared
            void Write(const Only& value); // site:take-value
        };
        struct Holder {
            Only value; // site:field
        };
        Only global; // site:global
        bbt_co_domain_only void StaticLocal() {
            static Only value; // site:static
        }
    ''',
    'D05': '''\
        #include <bbt/coroutine/coroutine.hpp>
        #include <thread>
        bbt_co_domain_only void ThreadEscape() {
            auto value = std::make_shared<Only>();
            std::thread thread([](std::shared_ptr<Only>) {}, value); // site:thread
            thread.join();
        }
        bbt_co_domain_only void HostEscape(HostHookContext& ctx) {
            Only value;
            ctx.OnMainTaskDone([value] { (void)&value; }); // site:host
        }
        bbt_co_domain_only void LaunchEscape() {
            Only value;
            bbtco [value] { (void)&value; }; // site:launch
        }
        bbt_co_domain_only void SchedulerEscape() {
            auto value = std::make_shared<Only>();
            g_scheduler->RegistCoroutineTask([value] { (void)&value; }); // site:scheduler
        }
        bbt_co_domain_only void FireEscape() {
            std::weak_ptr<Only> value;
            bbt_co_fire bbt_co_bind([value] { (void)&value; }); // site:fire
        }
    ''',
}

GAPS = {
    'indirect': ('''\
        bbt_co_domain_only void Indirect(void (*callback)()) {
            callback(); // site:indirect
        }
    ''', 'indirect call'),
    'erased': ('''\
        #include <bbt/coroutine/coroutine.hpp>
        void Submit(std::function<void()> callback) {
            g_scheduler->RegistCoroutineTask(callback); // site:erased
        }
    ''', 'not a direct lambda'),
    'untrusted-class': ('''\
        namespace fake {
        struct CoRuntimeOnly {}; // site:untrusted-class
        }
    ''', 'untrusted CoRuntimeOnly'),
    'untrusted-class-macro': ('''\
        struct Ordinary {};
        #define CoRuntimeOnly Ordinary
        struct Pretender : CoRuntimeOnly {}; // site:untrusted-class-macro
    ''', 'untrusted CoRuntimeOnly'),
    'untrusted-domain-macro': ('''\
        #undef bbt_co_domain_only
        #define bbt_co_domain_only
        bbt_co_domain_only void FakeMarker() {} // site:untrusted-domain-macro
    ''', 'untrusted annotation: bbt_co_domain_only'),
}


class Project(cli.Project):
    def __init__(self, work, source, *, external=False):
        self.root = work / 'scan'
        self.root.mkdir()
        self.headers = work / 'external' if external else self.root
        shutil.copytree(cli.REPO / 'bbt', self.headers / 'bbt')
        self.tus = (TU,)
        self.source = PRELUDE + '\n' + textwrap.dedent(source)
        (self.root / TU).write_text(self.source, encoding='utf-8')
        compiler = shutil.which('c++')
        if not compiler:
            raise RuntimeError('c++ must be on PATH for the acceptance CDB')
        self.arguments = [str(Path(compiler).absolute()), '-std=c++17', '-I', str(self.headers),
                          '-fsyntax-only', *cli.boost_include_args(), str(self.root / TU)]
        self.write_command()

    def write_command(self, tu=TU):
        file = str(self.root / tu)
        self.write_cdb([dict(directory=str(self.root), file=file, arguments=[*self.arguments[:-1], file])])


class DomainAcceptance(cli.Oracle):
    @classmethod
    def setUpClass(cls):
        cli.PluginAcceptance.setUpClass()
        cls.checker = cli.PluginAcceptance.cli
        cls.plugin = Path(os.environ.get('BBT_DOMAIN_PLUGIN', cli.PLUGIN)).resolve(strict=True)

    def project(self, source, *, external=False):
        work = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        project = Project(work, source, external=external)
        self.assert_syntax(project)
        return project

    def assert_syntax(self, project):
        result = subprocess.run(project.arguments, cwd=project.root, capture_output=True, text=True,
                                encoding='utf-8', timeout=60, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)

    def invoke(self, project, checks, *, lang='en'):
        cmd = [sys.executable, '-IB', str(self.checker), '--root', str(project.root), '--tu', TU,
               '--plugin', str(self.plugin), '--format', 'json', '--lang', lang]
        if project.headers != project.root:
            self.assertFalse((project.root / 'bbt').exists())
            cmd += ['--header-root', f'bbtco={project.headers}']
        for check in checks:
            cmd += ['--check', check]
        result = subprocess.run(cmd, cwd=project.root.parent, capture_output=True, text=True,
                                encoding='utf-8', timeout=60, check=False)
        try:
            report = json.loads(result.stdout)
        except json.JSONDecodeError:
            self.fail(f'expected one JSON report: {cmd!r}\n{result.stdout}\n{result.stderr}')
        self.assertEqual(result.returncode, report['exit'], report)
        self.assertEqual(report['targets'], [TU], report)
        if report['exit'] != 2:
            self.assertCountEqual(report['checks'], checks, report)
            package, = [pkg for pkg in report['packages'] if pkg['package'] == 'bbtco']
            # The pinned in-repo driver always uses --root and does not report a separate header root.
            if not IN_REPO_ONLY or 'header_root' in package:
                self.assertEqual(package['header_root'], str(project.headers), package)
        return report

    def assert_clean(self, report):
        self.assertEqual(report['parsed'], [TU], report)
        self.assertEqual((report['exit'], report['findings'], report['gaps']), (0, [], []), report)

    def assert_violation(self, project, report, rule, sites):
        self.assertEqual(report['parsed'], [TU], report)
        self.assertEqual((report['exit'], report['gaps']), (1, []), report)
        rows = self.assert_findings(project, report, *((rule, TU, label) for label in sites))
        for row in rows.values():
            path = row['facts']['path']
            self.assertIsInstance(path, list, row)
            self.assertTrue(path, row)
            self.assertTrue(cli.has_location(path, TU, row['line']), row)
        for (_, _, label), row in rows.items():
            if label.endswith('-helper'):
                marker = f'/* proof:{label.removesuffix("-helper")} */'
                line, = [n for n, text in enumerate(project.source.splitlines(), 1) if text.endswith(marker)]
                self.assert_evidence(row, TU, line)
        return rows

    def test_legal_managed_and_native_paths(self):
        self.assert_clean(self.invoke(self.project(LEGAL), RULES))

    def test_nested_callable_payloads(self):
        project = self.project('''\
            #include <bbt/coroutine/coroutine.hpp>
            #include <thread>
            static auto MakeRestricted(const Only& value) { return [value] {}; }
            bbt_co_domain_only void Submit() {
                Only value;
                auto hidden = [value] {};
                auto copied = hidden;
                auto moved = std::move(copied);
                bbtco [fn = moved] { fn(); }; // site:nested
                std::thread thread([hidden] {}); // site:thread-copy
                thread.join();
                auto returned = MakeRestricted(value);
                g_scheduler->RegistCoroutineTask([returned] {}); // site:returned
            }
        ''')
        self.assert_violation(project, self.invoke(project, ('D05', 'D06')), 'D05',
                              ('nested', 'thread-copy', 'returned'))

    def test_transitive_implicit_captures(self):
        project = self.project('''\
            #include <bbt/coroutine/coroutine.hpp>
            bbt_co_domain_only void Submit() {
                Only v;
                auto hidden = [v] {};
                bbtco [=] { // site:transitive
                    auto inner = [=] { hidden(); };
                    inner();
                };
            }
            void SubmitPlain(int n) {
                auto hidden = [n] {};
                bbtco [=] {
                    auto inner = [=] { hidden(); };
                    inner();
                };
            }
            void ConstructInside() {
                bbtco [=] {
                    Only v;
                    auto inner = [=] { (void)&v; };
                    inner();
                };
            }
        ''')
        self.assert_violation(project, self.invoke(project, ('D05', 'D06')), 'D05', ('transitive',))

    def test_unknown_callable_payloads_fail_closed(self):
        project = self.project('''\
            #include <bbt/coroutine/coroutine.hpp>
            static auto MakeHidden(int n) { return [n] { return n; }; }
            void Submit(std::function<void()> erased) {
                auto hidden = MakeHidden(1);
                bbtco [hidden] {}; // site:returned
                g_scheduler->RegistCoroutineTask([fn = erased] {}); // site:erased
            }
        ''')
        report = self.invoke(project, ('D05', 'D06'))
        self.assertEqual((report['exit'], report['findings'], report['parsed']), (2, [], [TU]), report)
        self.assertEqual({(gap['code'], int(gap['reason'].split(':')[1])) for gap in report['gaps']},
                         {('D06', project.line(TU, site)) for site in ('returned', 'erased')}, report)

    def test_plain_data_and_locally_proven_closure_payloads(self):
        self.assert_clean(self.invoke(self.project('''\
            #include <bbt/coroutine/coroutine.hpp>
            #include <string>
            struct Value { int number; };
            void Submit(int n, std::string word, Value value, std::shared_ptr<int> ptr) {
                auto hidden = [n, word, value, ptr] {};
                auto copied = hidden;
                g_scheduler->RegistCoroutineTask([fn = std::move(copied)] { fn(); });
            }
        '''), RULES))

    def test_defaults_apply_only_at_omitted_arguments_and_members(self):
        project = self.project('''\
            static int Read(int n, int other = Only{}.Get());
            static int Read(int n, int other) { return n + other; }
            struct Implicit { int value = Only{}.Get(); };
            struct Nested { Implicit member; };
            struct Defaulted { int value = Only{}.Get(); Defaulted() = default; };
            struct Explicit {
                int value = Only{}.Get();
                Explicit() {}
                explicit Explicit(int n) : value(n) {}
            };
            struct Arg { Arg(int value = Only{}.Get()) {} };
            bbt_co_native_only int DefaultArgument() {
                return Read(1); // site:arg
            }
            bbt_co_native_only void ImplicitDefault() {
                Implicit value; // site:implicit
            }
            bbt_co_native_only void ExplicitDefault() {
                Explicit value; // site:explicit-ctor
            }
            bbt_co_native_only void DefaultedDefault() {
                Defaulted value; // site:defaulted-ctor
            }
            bbt_co_native_only void AggregateDefault() {
                Implicit value{}; // site:aggregate
            }
            bbt_co_native_only void NestedAggregateDefault() {
                Nested nested{}; // site:nested-aggregate
            }
            bbt_co_native_only void ConstructorArgument() {
                Arg value; // site:ctor-arg
            }
            bbt_co_native_only int LambdaDefault() {
                auto read = [](int n = Only{}.Get()) { return n; };
                return read(); // site:lambda-arg
            }
            bbt_co_native_only void Overrides() {
                (void)Read(1, 2);
                Explicit ctor(3);
                Implicit aggregate{4};
                Nested nested{{4}};
                Implicit copy(aggregate);
                Arg explicit_arg(5);
                auto read = [](int n = Only{}.Get()) { return n; };
                (void)read(6);
            }
        ''')
        self.assert_violation(project, self.invoke(project, ('D01', 'D06')), 'D01',
                              ('arg', 'implicit', 'explicit-ctor', 'defaulted-ctor', 'aggregate',
                               'nested-aggregate', 'ctor-arg', 'lambda-arg'))

    def test_unavailable_constructor_definition_fails_closed(self):
        project = self.project('''\
            struct Unavailable { int value = Only{}.Get(); Unavailable(); };
            int main() {
                Unavailable value; // site:unknown-constructor
            }
        ''')
        report = self.invoke(project, ('D01', 'D06'))
        self.assertEqual((report['exit'], report['findings'], report['parsed']), (2, [], [TU]), report)
        gap, = report['gaps']
        self.assertEqual(gap['code'], 'D06', report)
        self.assertIn(f'{TU}:{project.line(TU, "unknown-constructor")}:', gap['reason'])

    def test_main_completion_callback_requires_both_domains(self):
        project = self.project('''\
            #include <bbt/coroutine/coroutine.hpp>
            bbt_co_native_only void Native() {}
            bbt_co_domain_only void Co() {}
            int bbtco_main_host_hook(HostHookContext& context) {
                context.OnMainTaskDone([] {
                    Native(); // site:native
                });
                context.OnMainTaskDone([] {
                    Co(); // site:co
                });
                context.OnMainTaskDone([value = 1] { (void)value; });
                return 0;
            }
        ''')
        self.assert_violation(project, self.invoke(project, RULES), 'D01', ('native', 'co'))

    def test_main_completion_callback_uses_omitted_defaults(self):
        project = self.project('''\
            #include <bbt/coroutine/coroutine.hpp>
            bbt_co_native_only int NativeFn() { return 1; }
            int bbtco_main_host_hook(HostHookContext& ctx) {
                ctx.OnMainTaskDone([](int n = Only::Count()) { // site:co-default
                    (void)n;
                });
                ctx.OnMainTaskDone([](int n = NativeFn()) { // site:native-default
                    (void)n;
                });
                ctx.OnMainTaskDone([](int n = 1) { (void)n; });
                return 0;
            }
        ''')
        self.assert_violation(project, self.invoke(project, RULES), 'D01', ('co-default', 'native-default'))

    def test_rule_sites_paths_and_bilingual_guidance(self):
        for rule, source in VIOLATIONS.items():
            with self.subTest(rule=rule):
                project = self.project(source)
                sites = [line.rsplit('// site:', 1)[1] for line in source.splitlines() if '// site:' in line]
                en = self.invoke(project, (rule,))
                zh = self.invoke(project, (rule,), lang='zh')
                left = self.assert_violation(project, en, rule, sites)
                right = self.assert_violation(project, zh, rule, sites)
                for site, row in left.items():
                    for field in ('id', 'key', 'fingerprint', 'facts'):
                        self.assertEqual(row[field], right[site][field])
                    self.assertNotRegex(row['message'], cli.HAN)
                    self.assertRegex(right[site]['message'], cli.HAN)
                self.assertTrue(left)
                key = next(iter(left.values()))['key']
                for report, chinese in ((en, False), (zh, True)):
                    self.assertEqual(set(report['guidance']), {key})
                    guide = report['guidance'][key]
                    self.assertTrue(guide['solutions'], guide)
                    fields = [guide[k] for k in ('title', 'why', 'bad_example', 'caveats')]
                    fields.extend(solution[k] for solution in guide['solutions'] for k in ('intent', 'advice', 'example'))
                    self.assertTrue(all(value.strip() for value in fields), guide)
                    self.assertEqual(bool(cli.HAN.search(' '.join(fields))), chinese, guide)

    def test_incomplete_evidence_fails_closed(self):
        for site, (source, reason) in GAPS.items():
            with self.subTest(site=site):
                project = self.project(source)
                report = self.invoke(project, ('D06',))
                self.assertEqual(report['parsed'], [TU], report)
                self.assertEqual((report['exit'], report['findings']), (2, []), report)
                self.assertTrue(report['gaps'], report)
                for gap in report['gaps']:
                    self.assertEqual(gap['code'], 'D06', gap)
                self.assertTrue(any(reason in gap['reason'] and f'{TU}:{project.line(TU, site)}:' in gap['reason']
                                    for gap in report['gaps']), report['gaps'])

    @unittest.skipIf(IN_REPO_ONLY, 'external consumer requires --header-root')
    def test_external_consumer_uses_matching_pins(self):
        good = self.project('bbt_co_domain_only int Read() { return Only{}.Get(); }\n', external=True)
        self.assert_clean(self.invoke(good, RULES))
        bad = self.project('bbt_co_native_only void Native() { Only value; } // site:native\n', external=True)
        self.assert_violation(bad, self.invoke(bad, RULES), 'D01', ('native',))

    @unittest.skipIf(IN_REPO_ONLY, 'external consumer requires --header-root')
    def test_external_consumer_fails_closed_on_drift_spoof_and_missing_tu(self):
        for case in ('drift', 'spoof', 'missing'):
            with self.subTest(case=case):
                project = self.project('bbt_co_domain_only int Read() { return Only{}.Get(); }\n', external=True)
                self.assert_clean(self.invoke(project, RULES))
                if case == 'drift':
                    with (project.headers / MARKER).open('ab') as out:
                        out.write(b'\n')
                elif case == 'spoof':
                    spoof = project.root.parent / 'spoof'
                    shutil.copytree(project.headers, spoof)
                    project.arguments[3] = str(spoof)
                    project.write_command()
                    self.assert_syntax(project)
                else:
                    (project.root / 'other.cc').write_text('int Other() { return 0; }\n', encoding='utf-8')
                    project.write_command('other.cc')
                report = self.invoke(project, RULES)
                self.assertEqual(report['exit'], 2, report)
                code, reason = {
                    'drift': ('PLUGIN', MARKER),
                    'spoof': ('D06', f'untrusted header: {MARKER}'),
                    'missing': ('NO_AST', 'compilation command'),
                }[case]
                self.assertTrue(any(gap['code'] == code and reason in gap['reason']
                                    for gap in report['gaps']), report)
                if case == 'missing':
                    self.assertNotIn(TU, report['parsed'], report)


if __name__ == '__main__':
    unittest.main()
