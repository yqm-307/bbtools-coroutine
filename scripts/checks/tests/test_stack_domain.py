"""Execution-stack domain contracts, independent of may-suspend effects."""
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch

import test_plugin_cli as cli

REPO = Path(__file__).resolve().parents[3]
PLUGIN = REPO / 'scripts/checks/plugin.json'

class StackDomain(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        check = Path(os.environ.get('BBT_CHECK', ''))
        if not check.is_absolute() or not check.is_file():
            raise RuntimeError('set BBT_CHECK to the absolute path of a trusted bbt_check.py')
        cls.check = check.resolve(strict=True)

    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        shutil.copytree(REPO / 'bbt', self.root / 'bbt')

    def run_check(self, source, *checks, options=()):
        name = 'entry.cc'
        file = self.root / name
        compiler = shutil.which('c++') or shutil.which('g++')
        if not compiler:
            raise RuntimeError('c++ or g++ must be on PATH for the acceptance CDB')
        file.write_text(source, encoding='utf-8')
        commands = [dict(directory=str(self.root), file=str(file),
                         arguments=[str(Path(compiler).absolute()), '-std=c++17',
                                    '-I', str(self.root), '-fsyntax-only',
                                    *cli.boost_include_args(), str(file)])]
        (self.root / 'compile_commands.json').write_text(json.dumps(commands), encoding='utf-8')
        cmd = [sys.executable, '-IB', str(self.check),'--root',str(self.root),'--plugin',str(PLUGIN),
               '--tu',name,'--format','json']
        cmd += [arg for check in checks for arg in ('--check', check)]
        cmd += [arg for opt in options for arg in ('--option', opt)]
        p = subprocess.run(cmd, text=True, capture_output=True, timeout=60)
        try:
            report = json.loads(p.stdout)
        except json.JSONDecodeError:
            self.fail(f'{cmd!r}: exit {p.returncode}\n{p.stdout}\n{p.stderr}')
        self.assertEqual(report['exit'], p.returncode, report)
        return p.returncode, report

    def test_sync_and_nested_entry(self):
        src = '''#include <bbt/coroutine/coroutine.hpp>
struct Payload { char buf[600]; };
void ParseHeader() { Payload sync_object; }
void child() { char nested_helper[600]; }
void outsider() { char unrelated[600]; }
int main() {
    char host[2050];
    bbtco [] {
        char parent[300];
        ParseHeader();
        bbtco [] { char nested[600]; child(); };
    };
}
'''
        status, report = self.run_check(src, 'S01', options=(
            'S01.warn_bytes=256', 'S01.regular_bytes=512', 'S01.high_bytes=1024',
            'S01.unknown_warn_bytes=512', 'S01.unknown_regular_bytes=512',
            'S01.non_coroutine_warn_bytes=2048', 'S01.non_coroutine_regular_bytes=2048',
            'S01.non_coroutine_high_bytes=2048',
        ))
        self.assertEqual(status, 0, report)
        self.assertEqual(report['gaps'], [])
        self.assertCountEqual([
            (f['symbol'], f['line'], f['facts']['stack_domain'], f['facts']['size_bytes'], f['facts']['priority'])
            for f in report['findings']
        ], [('sync_object', 3, 'coroutine_reachable', 600, 'regular'),
            ('nested_helper', 4, 'coroutine_reachable', 600, 'regular'),
            ('unrelated', 5, 'unknown_domain', 600, 'regular'),
            ('host', 7, 'non_coroutine', 2050, 'high'),
            ('parent', 9, 'coroutine_reachable', 300, 'low'),
            ('nested', 11, 'coroutine_reachable', 600, 'regular')])

    def test_named_and_direct_submission(self):
        src = '''#include <bbt/coroutine/coroutine.hpp>
#include <bbt/coroutine/detail/Coroutine.hpp>
using bbt::coroutine::detail::Scheduler;
using bbt::coroutine::detail::Coroutine;
using bbt::coroutine::detail::CoroutineCallback;
void named() { char named_obj[600]; }
void static_helper() { char helper_obj[600]; }
struct X {
  static void work() { char static_obj[600]; static_helper(); }
  static void macro_work() { char macro_obj[600]; }
};
struct Ignore {
  template<class T> Ignore(T) {}
  void operator()() const {}
};
void unused() { char unused_obj[600]; }
void startup(Scheduler& s, bbt::coroutine::pool::CoPool& pool,
             bbt::coroutine::HostHookContext& host) {
  char submitter[600];
  s.RegistCoroutineTask([] { char reg[600]; });
  s.RegistCoroutineTask(16384, &named);
  s.RegistCoroutineTask(&X::work);
  s.RegistCoroutineTask(Ignore(&unused));
  s.RegistCoroutineTask(CoroutineCallback([] { char alias_obj[600]; }));
  bbtco Ignore([] { char ignored[600]; });
  bbtco (X::macro_work);
  bbtco std::function<void ()>{[] { char erased_obj[600]; }};
  bbtco static_cast<CoroutineCallback>([] { char cast_obj[600]; });
  bbtco_ev_t(1) std::function<void (int, short)>([](int, short) { char event_obj[600]; });
  pool.Submit([] { char pool_obj[600]; });
  host.OnMainTaskDone([] { char host_obj[600]; });
  Coroutine::Create(16384, [] { char created[600]; });
}
int bbtco_main() { char managed_obj[600]; return 0; }
BBTCO_MAIN()
'''
        status, report = self.run_check(src, 'S01')
        self.assertEqual(status, 0, report)
        self.assertEqual(report['parsed'], ['entry.cc'])
        self.assertCountEqual([(f['symbol'], f['facts']['stack_domain']) for f in report['findings']], [
            ('named_obj', 'coroutine_reachable'),
            ('reg', 'coroutine_reachable'),
            ('static_obj', 'coroutine_reachable'),
            ('helper_obj', 'coroutine_reachable'),
            ('macro_obj', 'coroutine_reachable'),
            ('alias_obj', 'coroutine_reachable'),
            ('erased_obj', 'coroutine_reachable'),
            ('cast_obj', 'coroutine_reachable'),
            ('event_obj', 'coroutine_reachable'),
            ('pool_obj', 'coroutine_reachable'),
            ('created', 'coroutine_reachable'),
            ('managed_obj', 'coroutine_reachable'),
            ('submitter', 'unknown_domain'),
            ('unused_obj', 'unknown_domain'),
            ('ignored', 'unknown_domain'),
            ('host_obj', 'unknown_domain'),
        ])

    def test_targeted_submission_cuts_real_ast_edges_but_not_argument_evaluation(self):
        src = '''#include <bbt/coroutine/coroutine.hpp>
using bbt::coroutine::detail::Scheduler;
namespace bbt::coroutine::detail {
// Give the real declaration an observable callee path in this AST-only
// fixture. The nested submit must not propagate across that call edge.
void registration_helper() { char registration_local[600]; }
void Scheduler::RegistCoroutineTaskOn(ProcesserId, size_t, const CoroutineCallback&, const char*) {
    registration_helper();
}
}
namespace user {
struct Scheduler {
    void RegistCoroutineTaskOn(unsigned long, const std::function<void()>&) {
        char ordinary_callee[600];
    }
};
}
Scheduler& scheduler();
int processer(void*);
int stack_size() { char size_local[600]; return 16384; }
void child_helper() { char child_local[600]; }
int main() {
    scheduler().RegistCoroutineTaskOn(
        processer(__builtin_alloca(32)),
        [value = __builtin_alloca(64)] {
            char parent_local[600];
            (void)value;
            scheduler().RegistCoroutineTaskOn(0, stack_size(), [] {
                char nested_local[600];
                child_helper();
            });
            user::Scheduler{}.RegistCoroutineTaskOn(0, [] { char not_an_entry[600]; });
        });
}
'''
        status, report = self.run_check(src, 'S01', 'S03')
        self.assertEqual(status, 0, report)
        self.assertEqual(report['parsed'], ['entry.cc'])
        self.assertEqual(report['gaps'], [])
        self.assertCountEqual([
            (f['symbol'], f['facts']['stack_domain']) for f in report['findings'] if f['id'] == 'S01'
        ], [
            ('parent_local', 'coroutine_reachable'),
            ('size_local', 'coroutine_reachable'),
            ('nested_local', 'coroutine_reachable'),
            ('child_local', 'coroutine_reachable'),
            ('registration_local', 'unknown_domain'),
            ('ordinary_callee', 'coroutine_reachable'),
            ('not_an_entry', 'unknown_domain'),
        ])
        self.assertCountEqual([
            (f['line'], f['facts']['allocation'], f['facts']['stack_domain'])
            for f in report['findings'] if f['id'] == 'S03'
        ], [(line, 'alloca', 'non_coroutine') for line, text in enumerate(src.splitlines(), 1)
            if '__builtin_alloca' in text])

    def test_new_stack_edges_are_excluded_from_forward_graph(self):
        spec = importlib.util.spec_from_file_location('check_plugin_for_oracle', PLUGIN.with_name('plugin.py'))
        if spec is None or spec.loader is None:
            self.fail(f'cannot load plugin module from {PLUGIN.with_name("plugin.py")}')
        module = importlib.util.module_from_spec(spec)
        with patch.object(sys, 'path', [str(self.check.parent / 'core'), *sys.path]):
            with patch.dict(sys.modules, {spec.name: module}):
                spec.loader.exec_module(module)
        exported = {}
        ctx = SimpleNamespace(root=self.root, sources={}, state={}, checks=frozenset(), exports_requested=True,
                              publish_context=exported.__setitem__)
        graph = ctx.state['graph'] = module.Graph(ctx)
        graph.stack_entries.add('entry')
        graph.entries.add('boundary')  # Suspension-only entries do not seed the stack graph.
        a, b, c, d = (('entry.cc',i,1) for i in range(1,5))
        for name, site in zip(('entry','helper','boundary','under_boundary'), (a,b,c,d)):
            graph.stack_sites[name].add(site)
        graph.calls.extend([module.Call('entry','helper',b,False),module.Call('helper','boundary',c,False),
                            module.Call('boundary','under_boundary',d,False)])
        graph.new_stack_calls.add(('helper','boundary',c))
        module.publish_context(ctx)
        self.assertEqual(exported['stack_domain'], {a:'coroutine_reachable', b:'coroutine_reachable'})
        self.assertFalse(graph.finished)
        self.assertFalse(graph.gaps)

    def test_s07_independent_of_a07(self):
        src = '''#include <bbt/coroutine/coroutine.hpp>
template<int N> struct Buffer { char bytes[N]; };
void examine(void (*indirect)()) { Buffer<600> value; indirect(); }
'''
        alone, original = self.run_check(src, 'A07')
        self.assertEqual(alone, 2, original)
        status, merged = self.run_check(src,'S01','A07')
        self.assertEqual(status,2,merged)
        self.assertTrue(any(g['code']=='A07' for g in original['gaps']))
        self.assertEqual([g for g in merged['gaps'] if g['code']=='A07'], original['gaps'])
        gap, = [g for g in merged['gaps'] if g['id'] == 'S07']
        self.assertEqual((gap['code'], gap['file'], gap['line']), ('STACK_LAYOUT_UNKNOWN', 'entry.cc', 3))

if __name__ == '__main__':
    unittest.main(verbosity=2)