"""Safety contracts for the native-return coroutine API. Never start a parser here."""
from collections import defaultdict, deque
from dataclasses import dataclass, replace
from hashlib import sha256
from itertools import chain
import json
from pathlib import Path
import re
from urllib.parse import unquote, urlsplit

from design import Check
from design_ast import address, body, call_ref, children, function, reference, source_range, types, walk

API = 1
VERSION = '2.0'
CONTRACT = 'bbt.coroutine.v2'
SYNTAX = 'bbt/coroutine/syntax/'
CO_MARKER = 'bbt/coroutine/object/CoRuntimeOnly.hpp'
RUNTIME_MAIN = 'bbt/coroutine/runtime/RuntimeMain.hpp'
SCHEDULER = 'bbt/coroutine/detail/Scheduler.hpp'
CO_POOL = 'bbt/coroutine/pool/CoPool.hpp'
TASK_MACROS = {'bbtco', 'bbtco_ref', 'bbtco_desc', 'bbtco_noexcept'}
DOMAIN_RULES = {'D01', 'D02', 'D03', 'D04', 'D05', 'D06'}
RULES = {
    'A01': ('missing-async', 'Declare a suspending caller or move the work to a managed task',
            '调用者可能挂起，补上声明或把操作移到受管任务中',
            'void f() { bbt_co_await read_data(); }', 'bbt_co_async void f() { bbt_co_await read_data(); }'),
    'A02': ('missing-await', 'Mark this potentially suspending call', '这个调用可能挂起，紧贴调用补上标记',
            'read_data();', 'bbt_co_await read_data();'),
    'A03': ('sync-await', 'Remove the marker on this synchronous call', '调用已证同步，去掉多余标记',
            'bbt_co_await decode();', 'decode();'),
    'A04': ('async-redeclaration', 'Match the annotation on the declaration and definition',
            '声明与定义的挂起标注不一致，请同步修改',
            'bbt_co_async void f(); void f() { bbt_co_await read_data(); }',
            'bbt_co_async void f(); bbt_co_async void f() { bbt_co_await read_data(); }'),
    'A05': ('virtual-contract', 'Keep the override synchronous or revise the interface and all callers',
            '同步接口的重写不能引入挂起；保持同步，或同时修改接口和调用方',
            'bbt_co_async void draw() override { bbt_co_await read_data(); }',
            'void draw() override { draw_cached_data(); }'),
    'A06': ('redundant-async', 'Remove the annotation unless reserved by the API',
            '实现已证同步，若接口没有预留挂起能力，可去掉标注',
            'bbt_co_async int value() { return 1; }', 'int value() { return 1; }'),
    'A07': ('effect-unknown', 'Supply the missing declaration or a direct target', '提供缺失的声明或明确目标',
            'callback();', 'bbt_co_await read_data();'),
    'C01': ('native-lock-across-suspend', 'Release the thread lock before a possible suspension',
            '可能挂起时仍持有线程锁，请先结束临界区',
            'std::lock_guard guard(mu); update(); bbt_co_await fetch();',
            '{ std::lock_guard guard(mu); update(); } bbt_co_await fetch();'),
    'C02': ('tls-borrow-across-suspend', 'Reacquire thread-local state after resuming',
            '恢复执行时可能换了线程，请重新获取当前线程的数据',
            'auto& ref = tls; bbt_co_await fetch(); use(ref);',
            'bbt_co_await fetch(); auto& ref = tls; use(ref);'),
    'C03': ('detached-borrow', 'Give the detached task ownership of the data it needs',
            '后台任务可能比局部变量活得更久，请让任务持有所需数据',
            'int n = 1; bbtco [&n] { use(n); };', 'int n = 1; bbtco [n] { use(n); };'),
    'C04': ('operation-reuse', 'Create a new operation for each execution',
            '这个任务已经用过，请为每次执行单独创建任务',
            'auto t = bbt_co_bind(f); bbt_co_fire std::move(t); bbt_co_fire std::move(t);',
            'bbt_co_fire bbt_co_bind(f); bbt_co_fire bbt_co_bind(f);'),
    'D01': ('domain-violation', 'Keep this call in its required execution domain', '请在要求的执行域内调用',
            'int main() { Service service; }', 'int bbtco_main() { Service service; return 0; }\nBBTCO_MAIN()'),
    'D02': ('domain-redeclaration', 'Publish the same execution-domain contract at every declaration',
            '声明与定义须公开同一执行域约束', 'void f();\nvoid f() { Service::Create(); }',
            'bbt_co_domain_only void f();\nbbt_co_domain_only void f() { Service::Create(); }'),
    'D03': ('domain-widening', 'Do not widen a coroutine-only type through a member or base interface',
            '不要通过成员或基类接口扩大纯协程类型的调用域', 'Base& base = service;',
            'auto snapshot = service.Snapshot();'),
    'D04': ('domain-api-exposure', 'Keep coroutine-only types out of unrestricted interfaces and static storage',
            '普通接口与静态存储不得暴露纯协程类型', 'static std::shared_ptr<Service> service;',
            'bbt_co_domain_only void use(Service& service);'),
    'D05': ('domain-ownership-escape', 'Pass ordinary data, not coroutine-only capabilities, across this boundary',
            '跨域传普通数据，不传纯协程能力', 'bbtco [service] { service->Work(); };',
            'bbtco [request] { Service service; service.Work(request); };'),
    'D06': ('domain-unknown', 'Supply verifiable evidence for the execution domain', '补齐可验证的执行域证据',
            'bbtco erased_callback;', 'bbtco [] { DoWork(); };'),
}
SAFETY_NOTES = {
    'C01': ('A suspended task can block a worker or unlock from a different thread.', '线程可能被阻塞，恢复后也可能由另一个线程解锁。',
            'Check invariants again after reacquiring the lock.', '重新加锁后要再次核对共享状态。'),
    'C02': ('A reference still points into the original worker.', '引用仍然指向原线程的数据。',
            'Copy a value first if the original value is required.', '若需要原值，请在挂起前保存值副本。'),
    'C03': ('The submitter can return before the task runs.', '任务执行前，提交它的函数就可能已经返回。',
            'Copying a view or pointer does not copy its backing storage.', '复制视图或指针不会延长底层数据的寿命。'),
    'C04': ('Run or fire consumes a bound operation once.', '一次绑定只能供 Run 或 fire 消费一次。',
            'std::move alone does not run an operation.', '单独写 std::move 不会执行任务。'),
    'D01': ('A callable must satisfy every execution-domain requirement on its call path.', '调用链必须满足每一处执行域前提。',
            'An annotation states a precondition; it does not switch domains.', '标注只声明前提，不切换执行域。'),
    'D02': ('Other translation units may see only the declaration.', '其他编译单元可能只看到声明。',
            'Use the same annotation on the definition; async implies CoOnly.', '定义也要同步标注；async 隐含 CoOnly。'),
    'D03': ('An unrestricted base can be called or destroyed outside the coroutine runtime.', '普通基类可能在协程运行时以外被调用或销毁。',
            'Neither private inheritance nor smart pointers relax the type contract.', '私有继承和智能指针都不能放宽类型契约。'),
    'D04': ('Unrestricted interfaces and static storage can outlive the required domain.', '普通接口和静态存储可能越过所需执行域的寿命。',
            'A pointer, weak reference or nested wrapper can still expose a capability.', '指针、弱引用和嵌套包装仍可暴露能力。'),
    'D05': ('Detached captures can be destroyed on a native worker or on submission failure.', '独立任务的捕获可能在原生 worker 或提交失败路径上销毁。',
            'Moving a handle or erasing its type does not make its release safe.', '移动句柄或擦除类型并不能保证释放安全。'),
    'D06': ('An unresolved target or untrusted header cannot establish a domain contract.', '目标未解析或头文件来源不可信，无法建立执行域契约。',
            'Use the real compilation database and matching pinned headers; do not bypass the gap.',
            '使用真实编译数据库与匹配的固定头文件，不要绕过缺口。'),
}
ERRORS = {'A01', 'A02', 'A04', 'A05'} | (DOMAIN_RULES - {'D06'})


def guidance(rule, zh):
    slug, en, cn, bad, good = RULES[rule]
    title = cn if zh else en
    fixes = [dict(intent=title, advice=title, example=good)]
    if rule == 'A01':
        fixes.append(dict(intent='普通回调' if zh else 'Ordinary callback',
                          advice='允许独立提交时再拆出任务，核对捕获寿命。' if zh else
                          'Only detach when independent execution and capture lifetimes are valid.',
                          example='[] { bbtco [] { bbt_co_await read_data(); }; }'))
    if rule in SAFETY_NOTES:
        why, caveats = SAFETY_NOTES[rule][int(zh)::2]
        return dict(title=title, bad_example=bad, solutions=fixes, why=why, caveats=caveats)
    return dict(title=title, bad_example=bad, solutions=fixes,
                why='挂起可能让当前协程换线程恢复。' if zh else 'A suspension can resume on another worker.',
                caveats='空 await 不改变执行或参数求值。' if zh else 'Empty await does not change evaluation.')


def run(ctx, result):
    graph = ctx.state['graph']
    if not graph.finished:
        graph.finish()
    rule = result.check.source_ref
    legacy = ctx.checks - DOMAIN_RULES
    if legacy and rule == ('A07' if 'A07' in legacy else min(legacy)):
        for detail in sorted(graph.gaps):
            result.gap('A07', detail)
    domains = ctx.checks & DOMAIN_RULES
    if domains and rule == ('D06' if 'D06' in domains else min(domains)):
        for detail in sorted(graph.domains.gaps):
            result.gap('D06', detail)
    for (file, line, column), symbol, path in graph.rows[rule]:
        msg = RULES[rule][2 if ctx.lang == 'zh' else 1]
        facts = dict(column=column, path=[dict(symbol=s, file=p, line=n, column=c) for s, (p, n, c) in path])
        result.add(file, line, symbol, f'{symbol}: {msg}', facts, contract=CONTRACT + '/' + rule,
                   status='violation' if rule in ERRORS else 'candidate')


CHECKS = [Check(key, value[0], 'contract' if key in ERRORS else 'clue', run, missing_codes=('A07', 'D06'),
                guidance=lambda zh, rule=key: guidance(rule, zh)) for key, value in RULES.items()]


@dataclass(frozen=True)
class Decl:
    site: tuple
    marked: bool
    defined: bool
    virtual: bool = False
    base: str = ''


@dataclass(frozen=True)
class Call:
    caller: str
    target: str
    site: tuple
    marked: bool | None  # Unknown marker provenance need not erase a verified call edge.


def verified_header_uris(ctx, header_root):
    if hasattr(ctx, 'pinned_headers'):
        return {name: (header_root / name).as_uri() for name in ctx.pinned_headers}

    # The original driver verifies the pins but does not expose them to the plugin.
    # Use the manifest from the trusted installation, never one in the scan tree.
    source = Path(__file__)
    manifest = source.with_name('plugin.json')
    if manifest.is_relative_to(ctx.root) or manifest.resolve(strict=True) != manifest:
        raise ValueError('expected canonical plugin.json beside the trusted plugin.py')
    pins = json.loads(manifest.read_text(encoding='utf-8'))
    if sha256(source.read_bytes()).hexdigest() != pins['sha256']:
        raise ValueError('plugin.json does not match the installed plugin.py')
    uris = {}
    for name, digest in pins['headers'].items():
        relative = Path(name)
        header = ctx.root / relative
        if (relative.is_absolute() or '..' in relative.parts or header.resolve(strict=True) != header
                or not header.is_file() or sha256(header.read_bytes()).hexdigest() != digest):
            raise ValueError(f'invalid pinned header: {name}')
        uris[name] = header.as_uri()
    return uris


class Graph:
    def __init__(self, ctx):
        self.ctx = ctx
        self.header_root = getattr(ctx, 'header_root', ctx.root)
        self.pinned = verified_header_uris(ctx, self.header_root) if ctx.checks & DOMAIN_RULES else {}
        self.reachable = {source_uri(ctx.root, path) for path in ctx.sources}
        self.decls = defaultdict(list)
        self.calls = []
        self.entries = set()
        self.task_events = {}
        self.task_operands = {}
        self.thread_local_ids = defaultdict(set)
        self.storage = {}
        self.external_vars = defaultdict(dict)
        self.yield_sites = {}
        self.blocks = []
        self.suspensions = {}
        self.uncertain = set()
        self.names = {}
        self.gaps = set()
        self.indirect_call_gaps = set()
        self.rows = defaultdict(list)
        self.seen = set()
        self.forward = {}
        self.wrapped = []
        self.finished = False
        self.domains = DomainGraph(self) if ctx.checks & DOMAIN_RULES else None
        self.collect_stack_domains = getattr(ctx, 'exports_requested', False)
        self.stack_sites = defaultdict(set)
        self.stack_entries = set()
        self.new_stack_calls = set()
        self.native_entries = set()

    def gap(self, site, reason, caller=None, *, indirect_call=False):
        if caller:
            self.uncertain.add(caller)
        if indirect_call:
            self.indirect_call_gaps.add(site)
        path, line, col = site
        action = '请核对声明、宏来源和编译参数' if self.ctx.lang == 'zh' else 'verify declarations, macros and build flags'
        self.gaps.add(f'{path}:{line}:{col}: {reason}; {action}')

    def emit(self, rule, site, symbol, path):
        key = (rule, site, symbol) if rule in SAFETY_NOTES or rule == 'A02' else (rule, site)
        if rule not in self.ctx.checks or key in self.seen:
            return
        self.seen.add(key)
        evidence = [(self.names.get(usr, usr), loc) for usr, loc in path]
        self.rows[rule].append((site, self.names.get(symbol, symbol), evidence))

    def finish(self):
        self.resolve_wrappers()
        routes = {}
        definitions = {}
        outgoing = defaultdict(list)
        incoming = defaultdict(list)
        for usr, declarations in self.decls.items():
            for d in declarations:
                if d.marked:
                    routes.setdefault(usr, [(usr, d.site)])
                if d.defined:
                    definitions[usr] = d
            if usr in definitions:
                d = definitions[usr]
                for other in declarations:
                    if other.marked != d.marked:
                        self.emit('A04', d.site, usr, [(usr, d.site), (usr, other.site)])
        awaited = {}
        for edge in self.calls:
            if edge.marked:
                awaited.setdefault(edge.caller, edge.site)
            incoming[edge.target].append(edge)
            outgoing[edge.caller].append(edge)
            if edge.target not in routes and edge.target not in definitions:
                self.gap(edge.site, 'unknown contract: ' + edge.target, edge.caller)

        # Reverse BFS: one shortest witness, including through missing annotations and cycles.
        queue = deque(routes)
        while queue:
            target = queue.popleft()
            for edge in incoming[target]:
                if edge.caller not in routes:
                    routes[edge.caller] = [(edge.caller, edge.site)] + routes[target]
                    queue.append(edge.caller)
        # Prove sync from visible leaves only. Unknown calls and recursive cycles are not leaves.
        sync = set()
        pending = {u: len(outgoing[u]) for u in definitions if u not in self.uncertain}
        ready = deque(u for u, count in pending.items() if not count)
        while ready:
            u = ready.popleft()
            sync.add(u)
            if u in routes:
                continue
            for edge in incoming[u]:
                if edge.caller in pending:
                    pending[edge.caller] -= 1
                    if not pending[edge.caller]:
                        ready.append(edge.caller)
        for u, d in definitions.items():
            if u not in self.entries and not any(x.marked for x in self.decls[u]) and (u in routes or u in awaited):
                self.emit('A01', d.site, u, routes[u] if u in routes else [(u, awaited[u])])
            if d.marked and u in sync and not (d.virtual or d.base or len(self.decls[u]) > 1 or self.ctx.partial):
                proof = [(u, d.site)] + [(e.target, definitions[e.target].site) for e in outgoing[u]]
                self.emit('A06', d.site, u, proof)
            if d.base and u in routes and d.base in self.decls and not any(x.marked for x in self.decls[d.base]):
                self.emit('A05', d.site, u, [(d.base, self.decls[d.base][0].site)] + routes[u])
        for e in self.calls:
            if e.target in routes and e.marked is False:
                self.emit('A02', e.site, e.target, [(e.caller, e.site)] + routes[e.target])
            elif e.marked and e.target in sync and e.target not in routes:
                self.emit('A03', e.site, e.target, [(e.target, definitions[e.target].site)])
        self.suspensions = {e.site: [(e.caller, e.site)] + routes[e.target]
                            for e in self.calls if e.target in routes}
        for path, caller, block in self.blocks:
            if self.ctx.checks & {'C01', 'C02'}:
                check_thread_state(self, path, caller, block)
            if self.ctx.checks & {'C03', 'C04'}:
                check_task_flow(self, path, caller, block)
        if self.domains:
            self.domains.finish()
        self.finished = True

    def resolve_wrappers(self):
        for call, key in self.wrapped:
            chain = []
            while key and key[0] not in chain:
                name, uri, line, col = key
                chain.append(name)
                if name == 'bbt_co_await' and uri == (self.header_root / SYNTAX / 'Async.hpp').as_uri():
                    self.calls.append(call)
                    break
                key = self.forward.get((uri, line, col))
            else:
                self.gap(call.site, 'unverified wrapper: ' + str(chain), call.caller)
                self.calls.append(replace(call, marked=None))


# ponytail: one-argument identity wrappers only. General expansion provenance needs PPCallbacks.
FORWARD = re.compile(r'^[ \t]*#[ \t]*define[ \t]+(\w+)\((\w+)\)[ \t]+(bbt_co_await[ \t]+\2|(\w+)\(\2\))[ \t]*$', re.M)

ALIAS = re.compile(r'^[ \t]*#[ \t]*define[ \t]+(\w+)[ \t]+(bbt_co_await)[ \t]*$', re.M)
COMMENT = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'', re.S)
ZERO = {'line': 0, 'character': 0}


def pos_key(pos):
    return pos['line'], pos['character']

def symbols(items):
    for item in items:
        yield item['name'], item['selectionRange']['start']
        yield from symbols(item.get('children', ()))

INCLUDE = re.compile(r'^\s*#\s*include\s*(?:"([^"\n]+)"|<([^>\n]+)>)', re.M)


def source_uri(root, path):
    candidate = Path(path)
    return (candidate if candidate.is_absolute() else (root / candidate)).as_uri()


def prepare(ctx):
    """Only propose local and explicit --dep-root headers; clangd must confirm each include before use."""
    graph = ctx.state['graph'] = Graph(ctx)
    dep_roots = tuple(getattr(ctx, 'dep_roots', ()))
    todo = list(ctx.sources.items())
    while todo:
        path, text = todo.pop()
        path_obj = Path(path)
        base_dir = path_obj.parent if path_obj.is_absolute() else (ctx.root / path_obj.parent)
        for quoted, angled in INCLUDE.findall(text):
            include = quoted or angled
            if Path(include).is_absolute() or '..' in Path(include).parts:
                graph.gap((path, 1, 1), 'expected a project-local header: ' + include)
                if graph.domains:
                    graph.domains.gap((path, 1, 1), 'expected a project-local header: ' + include)
                continue
            header = None
            key = None
            candidates = [(base_dir / include, True)] if quoted else []
            candidates.append((ctx.root / include, True))
            for dep_root in dep_roots:
                candidates.append((dep_root / include, False))
            for cand, is_local in candidates:
                if cand.suffix in {'.h', '.hh', '.hpp', '.hxx'} and cand.is_file():
                    if cand.name.startswith('__T'):
                        header = None
                        break
                    if cand.resolve() != cand:
                        graph.gap((path, 1, 1), 'non-canonical header path: ' + include)
                        if graph.domains:
                            graph.domains.gap((path, 1, 1), 'non-canonical header path: ' + include)
                        header = None
                        break
                    header = cand
                    key = header.relative_to(ctx.root).as_posix() if is_local and header.is_relative_to(ctx.root) else str(header)
                    break
            if header is None or key is None:
                continue
            if (header.is_relative_to(graph.header_root / 'bbt/coroutine')
                    or key in ctx.declarations):
                continue
            limit = 256 if dep_roots else 64
            if len(ctx.declarations) >= limit:
                raise ValueError(f'more than {limit} declaration headers; narrow the selection')
            ctx.declarations.add(key)
            todo.append((key, header.read_text(encoding='utf-8')))


def inspect(ctx, path, tree, lookup):
    graph = ctx.state['graph']
    if path in ctx.declarations and source_uri(ctx.root, path) not in graph.reachable:
        graph.gap((path, 1, 1), 'unconfirmed include path')
        if graph.domains:
            graph.domains.gap((path, 1, 1), 'unconfirmed include path')
        return
    links = lookup('documentLink', ZERO) or []
    graph.reachable.update(link.get('target') for link in links)
    collector = Collector(graph, path, lookup)
    collector.collect(tree)
    if graph.domains:
        DomainCollector(collector).collect(tree, links)


def publish_context(ctx):
    """Publish execution-domain evidence without finishing the suspension graph."""
    graph = ctx.state['graph']
    # A wrapped edge already has direct callee evidence. Resolving the await
    # marker is the suspension rules' job and does not change stack ownership.
    direct = defaultdict(set)
    for edge in chain(graph.calls, (call for call, _ in graph.wrapped)):
        if (edge.caller, edge.target, edge.site) in graph.new_stack_calls:
            continue
        if any(d.virtual or d.base for d in graph.decls.get(edge.target, ())):
            continue
        direct[edge.caller].add(edge.target)
    reachable = graph.stack_entries | {
        usr for usr, decls in graph.decls.items() if any(d.marked for d in decls)
    }
    queue = deque(reachable)
    while queue:
        for target in direct[queue.popleft()] - reachable:
            reachable.add(target)
            queue.append(target)
    view = {site: 'non_coroutine' for usr in graph.native_entries for site in graph.stack_sites[usr]}
    view.update((site, 'coroutine_reachable') for usr in reachable for site in graph.stack_sites.get(usr, ()))
    ctx.publish_context('stack_domain', view)


# Bind these boundaries to the declaring class and header, not the callee spelling alone.
NEW_STACK = {
    'RegistCoroutineTask': ('Scheduler', 'Scheduler.hpp', (0, 1)),
    'RegistCoroutineTaskOn': ('Scheduler', 'Scheduler.hpp', (1, 2)),
    'Create': ('Coroutine', 'Coroutine.hpp', (1,)),
}
CALLABLE_WRAPPERS = {'ImplicitCast', 'MaterializeTemporary', 'CXXBindTemporary', 'ExprWithCleanups', 'Paren'}
STACK_CALLBACK_TYPES = {'std::function<void ()>', 'std::function<void (int, short)>'}


class Collector:
    def __init__(self, graph, path, lookup):
        self.graph = graph
        self.root = graph.ctx.root
        self.path = path
        self.text = graph.ctx.sources[path]
        self.clean = COMMENT.sub(lambda m: re.sub(r'[^\n]', ' ', m[0]), self.text)
        self.lookup_rpc = lookup
        self.lookups = {}
        self.ids = {}
        self.marked_spans = {}

    def lookup(self, method, pos):
        key = method, pos_key(pos)
        if key not in self.lookups:
            self.lookups[key] = self.lookup_rpc(method, pos)
        return self.lookups[key]

    def collect(self, tree):
        for m in (*FORWARD.finditer(self.clean), *ALIAS.finditer(self.clean)):
            target = (m[4] if m.re is FORWARD else None) or 'bbt_co_await'
            ref = self.definition(self.position(m.start(2 if m.re is ALIAS else 3)), target)
            if ref:
                key = (source_uri(self.root, self.path), *pos_key(self.position(m.start(1))))
                self.graph.forward[key] = (target, ref['uri'], *pos_key(ref['range']['start']))
        names = list(symbols(self.lookup('documentSymbol', ZERO) or []))
        self.symbols = names

        def visit(node):
            if node['kind'] == 'Var' and 'C02' in self.graph.ctx.checks:
                self.collect_storage(node, names)
            if node['kind'] in ('FunctionTemplate', 'ClassTemplate'):
                self.graph.gap(self.site(node), 'unsupported template body')
            elif function(node):
                if ' implicit ' not in node['arcana']:
                    self.declare(node, names)
            else:
                for child in children(node):
                    visit(child)
        visit(tree)
        if 'C02' in self.graph.ctx.checks and self.graph.ctx.declarations:
            self.collect_external_refs(tree)

    def variable_usr(self, pos, name):
        infos = self.lookup('symbolInfo', pos) or []
        if len(infos) == 1 and infos[0].get('name') == name:
            return infos[0].get('usr')
        return None

    def collect_storage(self, node, names):
        # Addresses identify declarations only inside this particular AST.
        tls = is_tls(node) and not any(t.endswith('&') for t in types(node))
        if tls:
            self.graph.thread_local_ids[self.path].add(address(node))
        if self.path not in self.graph.ctx.declarations or 'range' not in node:
            return
        span = node['range']
        for label, pos in names:
            if (label.rsplit('::', 1)[-1] == node.get('detail')
                    and pos_key(span['start']) <= pos_key(pos) < pos_key(span['end'])):
                if usr := self.variable_usr(pos, node['detail']):
                    self.graph.storage[usr] = tls
                break

    def collect_external_refs(self, tree):
        # Headers are inspected after the main AST. Save stable identifiers
        # while lookup is live and resolve storage only when tracing a borrow.
        local = {address(n) for n in walk(tree) if n['kind'] == 'Var'}
        external = self.graph.external_vars[self.path]
        for n in walk(tree):
            if n['kind'] != 'DeclRef' or ' Var ' not in n.get('arcana', ''):
                continue
            key = reference(n)
            if not key or key in local or key in external:
                continue
            external[key] = None
            name = n.get('detail')
            if name and 'range' in n:
                text = source_range(self.text, n['range'])
                if text.endswith(name):
                    pos = self.position(len(self.prefix(n['range']['end'])) - len(name))
                    external[key] = self.variable_usr(pos, name)

    def site(self, node):
        line, col = pos_key(node.get('range', {}).get('start', ZERO))
        return self.path, line + 1, col + 1

    def position(self, offset):
        before = self.text[:offset]
        return dict(line=before.count('\n'), character=len(before.split('\n')[-1].encode('utf-16-le')) // 2)

    def prefix(self, start):
        return source_range(self.clean, dict(start=ZERO, end=start))

    def definition(self, pos, name):
        infos = self.lookup('symbolInfo', pos) or []
        if not any(i.get('usr', '').endswith('@macro@' + name) for i in infos):
            return None
        refs = self.lookup('definition', pos) or []
        return refs[0] if len(refs) == 1 else None

    def trusted(self, pos, name):
        header = SYNTAX + ('Async.hpp' if name.startswith('bbt_co_') else 'SyntaxMacro.hpp')
        if name.startswith('BBTCO_MAIN'):
            header = SYNTAX + 'RuntimeMacros.hpp'
        if name in ('bbt_co_domain_only', 'bbt_co_native_only', 'BBT_CO_DOMAIN_CLASS_ATTR'):
            header = CO_MARKER
        ref = self.definition(pos, name)
        if ref and ref['uri'] == (self.graph.header_root / header).as_uri():
            line, col = pos_key(ref['range']['start'])
            return header, line + 1, col + 1
        return None

    def token(self, pos):
        suffix = self.clean[len(self.prefix(pos)):]
        match = re.match(r'\w+', suffix)
        return match[0] if match else ''

    def callee_position(self, ref):
        if not ref or not ref.get('range') or not (name := ref.get('detail')):
            return None
        span = ref['range']
        spelled = source_range(self.clean, span)
        if name.startswith('operator') and spelled.rstrip().endswith(name.removeprefix('operator')):
            return self.position(len(self.prefix(span['end'])) - len(name.removeprefix('operator')))
        match = re.search(r'(?<!\w)' + re.escape(name) + r'(?=\s*(?:<|$))', spelled)
        if match:
            return self.position(len(self.prefix(span['start'])) + match.start())
        return None

    C_STD_ALIASES = frozenset({
        'printf', 'puts',
        'tolower', 'toupper', 'isxdigit', 'isdigit', 'isalpha', 'isalnum', 'isspace', 'isprint', 'islower', 'isupper',
    })

    @classmethod
    def is_c_stdio_alias(cls, name, infos):
        return name in cls.C_STD_ALIASES and {i.get('usr') for i in infos} == {f'c:@N@std@UD@{name}', f'c:@F@{name}'}

    def task_callback(self, node, ref):
        """Return the callback argument index only for a resolved runtime API."""
        name = ref.get('detail', '') if ref else ''
        if name.startswith('RegistCoroutineTask'):
            owner, header = 'bbt::co::detail::Scheduler::', SCHEDULER
        elif name.startswith('Submit'):
            owner, header = 'bbt::co::pool::CoPool::', CO_POOL
        elif name == 'OnMainTaskDone':
            owner, header = 'bbt::co::HostHookContext::', RUNTIME_MAIN
        else:
            return None
        pos = self.callee_position(ref)
        if not pos or not self.origin(pos, header) or not any(
                i.get('containerName') == owner for i in self.lookup('symbolInfo', pos) or []):
            return None
        args = children(node)[1:]
        # The leading operands are routing/stack options; the rest are status/description.
        first = 1 if name == 'RegistCoroutineTaskOn' else 0
        if first < len(args) and any(t in ('bbt::co::StackRequest', 'StackRequest', 'size_t',
                                           'std::size_t', 'unsigned long', 'unsigned int') for t in types(args[first])):
            first += 1
        return first + 1

    def declare(self, node, names):
        g = self.graph
        if not node.get('range'):
            g.gap(self.site(node), 'missing declaration range')
            return
        start = node['range']['start']
        name = node.get('detail')
        if name == 'main' and (macro := self.token(start)).startswith('BBTCO_MAIN') and self.trusted(start, macro):
            for ref in walk(node):
                if ref['kind'] == 'DeclRef' and ref.get('detail') == 'bbtco_main':
                    if reference(ref) in self.ids:
                        usr = self.ids[reference(ref)]
                        g.entries.add(usr)
                        if g.collect_stack_domains:
                            # The trusted macro's reference has no source range for symbolInfo.
                            g.stack_entries.add(usr)
                        return
            g.gap(self.site(node), 'unresolved managed main')
            return
        begin, end = pos_key(start), pos_key(node['range']['end'])
        # clangd omits detail on constructors and qualifies out-of-line names.
        candidates = [(label.rsplit('::', 1)[-1], p) for label, p in names
                      if begin <= pos_key(p) < end and
                      (node['kind'] == 'CXXConstructor' or label.rsplit('::', 1)[-1] == name)]
        if len(candidates) != 1:
            g.gap(self.site(node), 'ambiguous declaration: ' + str(name))
            return
        name, pos = candidates[0]
        site = self.path, pos['line'] + 1, pos['character'] + 1
        infos = self.lookup('symbolInfo', pos) or []
        if len(infos) != 1 or not infos[0].get('usr'):
            g.gap(site, 'declaration without USR')
            return
        usr = infos[0]['usr']
        self.ids[address(node)] = usr
        g.names[usr] = name
        attrs = [x['arcana'] for x in children(node) if x['kind'] == 'Annotate' and '"bbt.may_suspend"' in x['arcana']]
        explicit = any(' Inherited ' not in a for a in attrs)
        marker = re.search(r'\bbbt_co_async\b[^;{}]*$', self.prefix(pos))
        marked = bool(marker and self.trusted(self.position(marker.start()), 'bbt_co_async'))
        if explicit != marked or bool(marker) != marked:
            g.gap(site, 'attribute/source mismatch', usr)
            return
        arc = node['arcana']
        overrides = re.findall(r'Overrides: \[ (0x[0-9a-f]+) [^\]]+? \]', arc)
        base = self.ids.get(overrides[0], '') if len(overrides) == 1 else ''
        if ('Overrides:' in arc or any(c['kind'] == 'Override' for c in children(node))) and not base:
            g.gap(site, 'unresolved override', usr)
        block = body(node)
        g.decls[usr].append(Decl(site, marked, bool(block), virtual=' virtual ' in arc, base=base))
        if block:
            if g.collect_stack_domains:
                g.stack_sites[usr].add(self.site(node))
                if node['kind'] == 'Function' and (usr == 'c:@F@main' or usr.startswith('c:@F@main#')):
                    g.native_entries.add(usr)
            g.blocks.append((self.path, usr, block))
            for child in children(node):
                if child.get('role') == 'constructor initializer':
                    self.visit(child, usr)
            self.visit(block, usr)

    def bind_yields(self, block, caller):
        # A macro-expanded Do can lose its range. Match only a single trusted
        # spelling in the exact sibling slot, with the expected expansion.
        items = children(block)
        for i, item in enumerate(items):
            if item['kind'] != 'Do' or 'range' in item:
                continue
            left = items[i - 1].get('range', {}).get('end') if i else block.get('range', {}).get('start')
            right = items[i + 1].get('range', {}).get('start') if i + 1 < len(items) else block.get('range', {}).get('end')
            if not left or not right or not any(n.get('detail') == 'YieldAndPushGCoQueue' for n in walk(item)):
                continue
            lo, hi = len(self.prefix(left)), len(self.prefix(right))
            match = re.fullmatch(r'\s*;?\s*(bbtco_yield)\s*', self.clean[lo:hi])
            if match:
                pos = self.position(lo + match.start(1))
                if origin := self.trusted(pos, 'bbtco_yield'):
                    site = self.path, pos['line'] + 1, pos['character'] + 1
                    self.graph.yield_sites[id(item)] = site
                    self.anchor('bbtco_yield', origin, caller, site, True)

    def visit(self, node, caller, entry=False, generated=False):
        kind = node['kind']
        if kind in ('CXXRecord', 'Record', 'UnaryExprOrTypeTrait', 'CXXNoexcept') or node.get('role') == 'type':
            return
        if kind == 'Lambda':
            site = self.site(node)
            uid = 'lambda:' + ':'.join(map(str, site))
            self.graph.decls[uid].append(Decl(site, False, True))
            self.graph.names[uid] = 'lambda'
            if self.graph.collect_stack_domains and 'range' in node:
                self.graph.stack_sites[uid].add(site)
            if entry:
                self.graph.entries.add(uid)
            for child in children(node):
                if child['kind'] == 'Compound':
                    self.graph.blocks.append((self.path, uid, child))
                self.visit(child, uid if child['kind'] == 'Compound' else caller)
            return
        if kind == 'Compound':
            self.bind_yields(node, caller)
        if kind == 'Do' and 'range' not in node:
            if id(node) not in self.graph.yield_sites:
                self.graph.gap(self.graph.decls[caller][-1].site, 'cannot locate expanded do statement', caller)
            return
        if kind in ('Do', 'Decl', 'DeclStmt') and 'range' in node:
            start = node['range']['start']
            macro = self.token(start)
            if macro in ('bbtco_yield', 'bbtco_wait_for') and (origin := self.trusted(start, macro)):
                self.anchor(macro, origin, caller, self.site(node), True)
                if macro == 'bbtco_yield':
                    return
                generated = True
            elif macro == 'bbtco_defer' and self.trusted(start, macro):
                generated = True
        callback = None
        if kind in CALL_KINDS and (not generated or 'range' in node):
            entry = self.call(node, caller)
            callback = self.graph.task_operands.get(id(node)) if entry else None
            if 'range' in node:
                start = node['range']['start']
                token = self.token(start)
                if ((token in TASK_MACROS or token.startswith('bbtco_ev_')) and self.trusted(start, token)):
                    generated = True
        for i, child in enumerate(children(node)):
            self.visit(child, caller, i == callback if callback is not None else entry and child is children(node)[-1], generated)

    def marker(self, node, caller, site):
        # Preorder visits the full call before a nested receiver with the
        # same start. One source marker can cover only the outer call.
        start = node['range']['start']
        end = pos_key(node['range']['end'])
        if site in self.marked_spans:
            if end < self.marked_spans[site]:
                return False
            self.graph.gap(site, 'ambiguous await target', caller)
            return None
        match = re.search(r'\b(\w+)\s*(\()?\s*$', self.prefix(start))
        if not match:
            return False
        pos, name = self.position(match.start()), match[1]
        if name == 'bbt_co_await' and not match[2]:
            self.marked_spans[site] = end
            if self.trusted(pos, name):
                return True
            self.graph.gap(site, 'untrusted await marker', caller)
            return None
        if name not in ('return', 'if', 'while', 'switch', 'throw') and (ref := self.definition(pos, name)):
            self.marked_spans[site] = end
            return name, ref['uri'], *pos_key(ref['range']['start'])
        return False

    def record(self, caller, target, site, marked):
        if isinstance(marked, tuple):
            self.graph.wrapped.append((Call(caller, target, site, True), marked))
        else:
            self.graph.calls.append(Call(caller, target, site, marked))

    def anchor(self, name, origin, caller, site, marked):
        if not self.graph.decls[name]:
            self.graph.decls[name].append(Decl(origin, True, False))
        self.record(caller, name, site, marked)

    def origin(self, pos, header):
        locations = self.lookup('declaration', pos) or []
        if len(locations) == 1 and locations[0]['uri'] == (self.graph.header_root / header).as_uri():
            line, col = pos_key(locations[0]['range']['start'])
            return header, line + 1, col + 1
        return None

    def stack_callback(self, arg):
        """Unwrap a directly supplied callable, never chase an alias or a factory."""
        while (kind := arg['kind']) not in ('Lambda', 'DeclRef'):
            if kind in ('CXXConstruct', 'CXXTemporaryObject', 'CXXFunctionalCast', 'CXXStaticCast', 'CStyleCast'):
                # Include desugared runtime aliases, but never unwrap user constructors.
                if not any(t.removeprefix('const ') in STACK_CALLBACK_TYPES for t in types(arg)[:2]):
                    return
            elif kind == 'UnaryOperator':
                if arg.get('detail') != '&' or any('::*' in t for t in types(arg)):
                    return
            elif kind not in CALLABLE_WRAPPERS:
                return
            parts = [c for c in children(arg) if c.get('role') == 'expression']
            if len(parts) != 1:
                return
            arg = parts[0]
        if 'range' not in arg:
            return
        if arg['kind'] == 'Lambda':
            self.graph.stack_entries.add('lambda:' + ':'.join(map(str, self.site(arg))))
        # A direct CXXMethod DeclRef is an lvalue only for a static method.
        elif re.search(r"\b(?:Function|lvalue CXXMethod) 0x[0-9a-f]+ '", arg.get('arcana', '')):
            end = arg['range']['end']
            infos = self.lookup('symbolInfo', dict(end, character=end['character'] - 1)) or []
            if len(infos) == 1 and infos[0].get('usr'):
                self.graph.stack_entries.add(infos[0]['usr'])

    def stack_boundary(self, name, usr, pos, caller, site, node):
        if name not in NEW_STACK:
            return
        owner, header, indexes = NEW_STACK[name]
        prefix = f'c:@N@bbt@N@co@N@detail@S@{owner}@F@{name}#'
        if not usr.startswith(prefix) or not self.origin(pos, 'bbt/coroutine/detail/' + header):
            return
        self.graph.new_stack_calls.add((caller, usr, site))
        args = children(node)[1:]
        for index in indexes:
            if index < len(args) and any('CoroutineCallback' in t or 'std::function<void ()>' in t
                                         for t in types(args[index])):
                self.stack_callback(args[index])
                break

    def call(self, node, caller):
        site, ref = self.site(node), call_ref(node)
        if not ref or 'range' not in node:
            self.graph.gap(site, 'call without direct target/range', caller, indirect_call='range' in node)
            return False
        start, name = node['range']['start'], ref.get('detail', '')
        token = self.token(start)
        if name in ('operator-', 'operator+') and (token in TASK_MACROS or token.startswith('bbtco_ev_')):
            if self.trusted(start, token):
                if self.graph.collect_stack_domains:
                    self.stack_callback(children(node)[-1])
                if not any(c['kind'] == 'Lambda' for c in walk(children(node)[-1])):
                    self.graph.gap(site, 'unsupported entry', caller)
                self.graph.task_events[id(node)] = 'entry'
                self.graph.task_operands[id(node)] = len(children(node)) - 1
                return True
        if name == 'BindAsyncOperation' and self.trusted(start, 'bbt_co_bind'):
            self.graph.task_events[id(node)] = 'bind'
            return False
        if name == 'operator->*' and self.trusted(start, 'bbt_co_fire'):
            self.graph.task_events[id(node)] = 'fire'
            return False
        if name == 'Hook_Sleep' and (origin := self.trusted(start, 'bbtco_sleep')):
            self.anchor('bbtco_sleep', origin, caller, site, self.marker(node, caller, site))
            return False
        if 'range' not in ref:
            self.graph.gap(site, 'missing callee span', caller)
            return False
        receiver = children(node)[1] if node['kind'] == 'CXXOperatorCall' else next(iter(children(ref)), {})
        if name == 'operator basic_string_view' and any(_TASK_STRING_TYPE.fullmatch(t) for t in types(receiver)):
            return False
        if name in ('operator[]', 'push_back') and 'std::vector<int>' in types(receiver):
            return False
        if name in ('operator->', 'operator*', 'operator bool') and any(
                t.removeprefix('const ').startswith(('std::__shared_ptr_access<', 'std::unique_ptr<', 'std::shared_ptr<'))
                for t in types(receiver)):
            return False
        if name == 'operator=' and any(t.startswith('bbt::co::detail::AsyncOperation<') for t in types(receiver)):
            return False
        if name == 'operator=' and any(t in ('std::optional<bbt::co::StackRequest>',
                                            'std::optional<bbt::co::StackConfig>') for t in types(receiver)):
            return False
        if index := self.task_callback(node, ref):
            if name != 'OnMainTaskDone':
                # A submission does not record a same-stack call to the API.
                # Seed the direct callback before the early return, including named functions.
                if self.graph.collect_stack_domains and index < len(children(node)):
                    self.stack_callback(children(node)[index])
                self.graph.task_events[id(node)] = 'entry'
                self.graph.task_operands[id(node)] = index
                return True
        pos = self.callee_position(ref)
        if pos is None:
            self.graph.gap(site, 'callee not spelled directly', caller)
            return False
        infos = self.lookup('symbolInfo', pos) or []
        if self.is_c_stdio_alias(name, infos):
            return False
        if len(infos) != 1 or 'ParmVar ' in ref['arcana']:
            self.graph.gap(site, 'indirect or ambiguous call: ' + name, caller, indirect_call=True)
            return False
        usr = infos[0]['usr']
        if usr.startswith('c:@N@std@'):
            if name in ('move', 'forward', 'ref', 'cref') or (name == 'make_unique' and 'std::unique_ptr<int>' in types(node)):
                return False
            if name in ('lock', 'unlock') and '@unique_lock@' in usr:
                return False
        if name == 'GetLocalCoroutineStackSize' and self.origin(pos, 'bbt/coroutine/coroutine.hpp'):
            return False
        if name == 'Release' and '@S@CoPool@F@Release#' in usr and self.origin(pos, CO_POOL):
            return False
        if name == 'Create':
            if usr.startswith('c:@N@bbt@N@co@N@pool@S@CoPool@F@Create#') and self.origin(pos, CO_POOL):
                return False
            if usr.startswith('c:@N@bbt@N@co@N@sync@') and ('@Chan@F@Create#' in usr or '@Chan>' in usr and '@F@Create#' in usr) and self.origin(
                    pos, 'bbt/coroutine/sync/Chan.hpp'):
                return False
            sync_factories = {
                'c:@N@bbt@N@co@N@sync@S@CoMutex@F@Create#S': 'bbt/coroutine/sync/CoMutex.hpp',
                'c:@N@bbt@N@co@N@sync@S@CoRWMutex@F@Create#S': 'bbt/coroutine/sync/CoRWMutex.hpp',
                'c:@N@bbt@N@co@N@sync@S@CoCond@F@Create#S': 'bbt/coroutine/sync/CoCond.hpp',
                'c:@N@bbt@N@co@N@sync@S@CoSignal@F@Create#S': 'bbt/coroutine/sync/CoSignal.hpp',
                'c:@N@bbt@N@co@N@sync@S@CoWaiter@F@Create#S': 'bbt/coroutine/sync/CoWaiter.hpp',
            }
            if (header := sync_factories.get(usr)) and self.origin(pos, header):
                return False
        if '@F@' not in usr:
            self.graph.gap(site, 'indirect or unsupported callee: ' + name, caller, indirect_call=True)
            return False
        if self.graph.collect_stack_domains:
            self.stack_boundary(name, usr, pos, caller, site, node)
        marked = self.marker(node, caller, site)
        if usr.startswith('c:@N@bbt@N@co@N@sync@') and ('@Chan@F@' in usr or '@Chan>' in usr):
            origin = self.origin(pos, 'bbt/coroutine/sync/Chan.hpp')
            if origin and name in ('Read', 'Write', 'ReadAll', 'TryRead', 'TryWrite'):
                if not name.startswith('Try') or len(children(node)) > 2:
                    self.anchor('Chan::' + name, origin, caller, site, marked)
                return False
        if name == 'Run' and 'AsyncOperation' in usr:
            if origin := self.origin(pos, SYNTAX + 'Async.hpp'):
                self.graph.task_events[id(node)] = 'run'
                self.anchor('AsyncOperation::Run', origin, caller, site, marked)
                return False
        self.record(caller, usr, site, marked)
        return False


def is_tls(node):
    # Clang marks TLS on VarDecl, not on DeclRefExpr.
    tail = node.get('arcana', '').rsplit("'", 1)[-1]
    return bool(re.search(r'\btls_(?:static|dynamic)\b', tail))


def check_thread_state(g, path, caller, block):
    """Check direct, function-local lock ownership and TLS borrows."""
    def site(node, end=False):
        if not end and id(node) in g.yield_sites:
            return g.yield_sites[id(node)]
        pos = node.get('range', {}).get('end' if end else 'start')
        return (path, pos['line'] + 1, pos['character'] + 1) if pos else None

    start, end = site(block), site(block, True)
    if not start or not end:
        return
    suspensions = {s: route for s, route in g.suspensions.items() if route[0][0] == caller and start <= s < end}
    if not suspensions:
        return

    def parts(node):
        if node.get('role') == 'type' or node['kind'] in (
            'CXXRecord', 'Record', 'UnaryExprOrTypeTrait', 'CXXNoexcept', 'CXXDefaultArg',
            'CXXDefaultInit', 'Requires', 'TypeTrait',
        ):
            return ()
        return tuple(c for c in children(node) if c.get('role') in ('expression', 'statement', 'declaration')
                     and not (node['kind'] == 'Lambda' and c['kind'] == 'Compound'))

    def nodes(node):
        yield node
        for child in parts(node):
            yield from nodes(child)

    def peel(node, wrappers=('Paren', 'ExprWithCleanups')):
        while node['kind'] in wrappers and len(parts(node)) == 1:
            node = parts(node)[0]
        return node

    def decl_ref(node):
        node = peel(node)
        return reference(node) if node['kind'] == 'DeclRef' else None

    def canonical(node):
        arc = node.get('arcana', '').split('NestedNameSpecifier', 1)[0]
        return (types({'arcana': arc}) or [''])[-1]

    def borrow_type(node):
        ty = canonical(node)
        if ty.endswith('&'):
            return 'ref'
        if re.search(r'\*(?:\s+(?:const|volatile))*$', ty):
            return 'ptr'
        return None

    def guard_type(node):
        ty = re.sub(r'^(?:(?:const|volatile)\s+)+', '', canonical(node))
        return ty in ('std::lock_guard<std::mutex>', 'std::unique_lock<std::mutex>')

    def automatic(node):
        tail = node.get('arcana', '').rsplit("'", 1)[-1].split()
        return not is_tls(node) and not {'static', 'extern'} & set(tail)

    tls = set(g.thread_local_ids[path])
    locals_ = {}
    jumps = False
    for node in nodes(block):
        if node['kind'] == 'Var' and node.get('detail'):
            ident = address(node)
            if is_tls(node) and borrow_type(node) != 'ref':
                tls.add(ident)
            elif (('C01' in g.ctx.checks and guard_type(node)) or
                  ('C02' in g.ctx.checks and borrow_type(node))) and automatic(node) and site(node) and ident:
                locals_[ident] = node
        jumps |= node['kind'] in ('Goto', 'IndirectGoto', 'Label')
    if not locals_:
        return

    points = {'Call', 'CXXOperatorCall', 'CXXMemberCall', 'Do', 'Decl', 'DeclStmt'}


    def origin(node, kind):
        node = peel(node, ('Paren', 'ImplicitCast', 'ExprWithCleanups'))
        if node['kind'] == 'InitList' and len(parts(node)) == 1:
            node = peel(parts(node)[0], ('Paren', 'ImplicitCast'))
        if kind == 'ptr':
            if node['kind'] != 'UnaryOperator' or node.get('detail') != '&' or len(parts(node)) != 1:
                return False
            node = parts(node)[0]
        key = decl_ref(node)
        if key in tls:
            return True
        external = g.external_vars[path]
        if key not in external:
            return False
        usr = external[key]
        if usr not in g.storage:
            g.gap(site(node) or start, 'unresolved variable storage for borrow', caller)
            return False
        return g.storage[usr]

    def guard_initial(node):
        init = parts(node)
        if len(init) != 1:
            return None
        ctor = peel(init[0], ('Paren', 'ExprWithCleanups', 'CXXBindTemporary', 'MaterializeTemporary'))
        if ctor['kind'] not in ('CXXConstruct', 'CXXTemporaryObject'):
            return None
        args = parts(ctor)
        if not args:
            return 'unbound'
        if canonical(args[0]).removesuffix(' &') != 'std::mutex':
            return None
        if len(args) == 1:
            return True
        if len(args) != 2:
            return None
        # Select by the constructor's resolved overload, not the tag's source spelling.
        arc = ctor.get('arcana', '')
        if 'defer_lock_t)' in arc or 'try_to_lock_t)' in arc:
            return False if 'defer_lock_t)' in arc else None
        return True if 'adopt_lock_t)' in arc else None

    def slot(ident):
        decl = locals_[ident]
        return decl['detail'], site(decl)

    def suspend(at, held, borrowed):
        for ident, owning in sorted(held.items(), key=lambda entry: site(locals_[entry[0]])):
            if owning:
                name, decl = slot(ident)
                g.emit('C01', at, name, [(name, decl)] + suspensions[at])
        for ident in borrowed:
            borrowed[ident] = borrowed[ident] or at

    def use(ident, node, borrowed):
        if (crossed := borrowed.get(ident)) and (at := site(node)):
            name, decl = slot(ident)
            route = suspensions[crossed]
            via = [] if any(loc == crossed for _, loc in route) else [('suspension', crossed)]
            g.emit('C02', at, name, [(name, decl)] + via + route + [(name, at)])

    def gap(at, reason):
        if at:
            g.gap(at, reason, caller)

    def hits(node):
        found = list(nodes(node))
        refs = {reference(n) for n in found if n['kind'] == 'DeclRef'}
        sites = {s for n in found if n['kind'] in points and (s := site(n)) in suspensions}
        possible = any(address(n) in locals_ and (guard_type(n) or
                       (borrow_type(n) and any(origin(c, borrow_type(n)) for c in parts(n))))
                       for n in found if n['kind'] == 'Var')
        return refs, sites, possible

    def obscure(node, held, borrowed, reason):
        refs, sites, possible = hits(node)
        affected = refs & (held.keys() | borrowed.keys())
        if affected or (sites and (any(held.values()) or borrowed or possible)):
            gap(site(node) or min(sites, default=None), reason)
        for ident in affected:
            held.pop(ident, None)
            borrowed.pop(ident, None)
        if sites:
            borrowed.clear()

    def expr(node, held, borrowed, deref=False, ref_access=False):
        k, at = node['kind'], site(node)
        kids = parts(node)
        if k == 'DeclRef':
            ident = reference(node)
            if ident in borrowed and (deref or (ref_access and borrow_type(locals_[ident]) == 'ref')):
                use(ident, node, borrowed)
            if ident in held:
                if not at or any(s >= at for s in suspensions):
                    gap(at, 'native lock escapes direct ownership tracking')
                del held[ident]
            return
        if k in ('ConditionalOperator', 'BinaryConditionalOperator') or (
            k == 'BinaryOperator' and node.get('detail') in ('&&', '||')
        ):
            obscure(node, held, borrowed, 'thread state in a conditional expression')
            return
        if k == 'BinaryOperator' and node.get('detail') == '=' and len(kids) == 2:
            lhs, rhs = kids
            ident = decl_ref(lhs)
            if ident in locals_ and borrow_type(locals_[ident]) == 'ptr':
                expr(rhs, held, borrowed)
                if origin(rhs, 'ptr'):
                    borrowed[ident] = None
                elif decl_ref(peel(rhs, ('Paren', 'ImplicitCast'))) != ident:
                    if hits(rhs)[0] & borrowed.keys():
                        gap(at, 'pointer rebinding through a TLS alias is not tracked')
                    borrowed.pop(ident, None)
                return
            expr(rhs, held, borrowed)
            expr(lhs, held, borrowed, ref_access=True)
            return
        if k == 'Var':
            ident = address(node)
            kind = borrow_type(node)
            for child in kids:
                if kind != 'ref' or decl_ref(child) not in borrowed:
                    expr(child, held, borrowed)
                else:
                    gap(site(child) or at, 'reference alias of a TLS borrow is not tracked')
            if ident not in locals_:
                return
            if guard_type(node):
                owning = guard_initial(node)
                if owning is None and any(s > at for s in suspensions):
                    gap(at, 'native lock initializer has unknown ownership')
                elif isinstance(owning, bool):
                    held[ident] = owning
            elif kind and len(kids) == 1 and origin(kids[0], kind):
                borrowed[ident] = None
            return
        if k == 'CXXMemberCall' and (member := call_ref(node)) and len(parts(member)) == 1:
            ident = decl_ref(parts(member)[0])
            if ident in held and len(kids) == 1 and reference(member):
                name = member.get('detail')
                if name in ('lock', 'unlock', 'owns_lock', 'operator bool'):
                    if name in ('lock', 'unlock'):
                        held[ident] = name == 'lock'
                    if at in suspensions:
                        suspend(at, held, borrowed)
                    return
        if k == 'UnaryOperator' and node.get('detail') == '&' and kids and (ident := decl_ref(kids[0])) in borrowed:
            gap(at, 'address of a TLS borrow escapes direct tracking')
            if borrow_type(locals_[ident]) == 'ptr':
                del borrowed[ident]
            return
        if k == 'CompoundAssignOperator' or (k == 'UnaryOperator' and node.get('detail') in ('++', '--')):
            ident = decl_ref(kids[0]) if kids else None
            if ident in borrowed and borrow_type(locals_[ident]) == 'ptr':
                obscure(node, held, borrowed, 'mutation of a TLS pointer outside direct rebinding')
                return
        if k == 'Lambda':
            # Capturing a reference directly does not access its referent.
            kids = tuple(c for c in kids if decl_ref(c) not in borrowed)
        if k in ('Call', 'CXXMemberCall', 'CXXOperatorCall', 'CXXConstruct', 'CXXTemporaryObject'):
            # A pointer lvalue passed without a value conversion can be rebound.
            for child in kids:
                ident = decl_ref(child)
                if ident in borrowed and borrow_type(locals_[ident]) == 'ptr':
                    gap(site(child) or at, 'TLS pointer passed by reference is not tracked')
                    del borrowed[ident]
        # A call runs after its operands; distinct relevant operands are not
        # ordered by their source positions. The comma operator is sequenced.
        if len(kids) > 1 and (k, node.get('detail')) != ('BinaryOperator', ','):
            effects = [hits(c) for c in kids]
            if (any(s for _, s, _ in effects)
                    and sum(bool(s or r & (held.keys() | borrowed.keys())) for r, s, _ in effects) > 1):
                obscure(node, held, borrowed, 'thread-state use and suspension have unclear operand order')
                return
        indirect = (k == 'UnaryOperator' and node.get('detail') == '*'
                    or k == 'ArraySubscript'
                    or k == 'Member' and bool(re.search(r'->\S+ 0x[0-9a-f]+', node.get('arcana', ''))))
        read_or_write = (k in ('Member', 'CompoundAssignOperator')
                         or k == 'UnaryOperator' and node.get('detail') in ('++', '--')
                         or k == 'ImplicitCast' and node.get('detail') == 'LValueToRValue')
        propagate = k in ('Paren', 'ImplicitCast', 'ExprWithCleanups')
        for child in kids:
            expr(child, held, borrowed, indirect or (propagate and deref),
                 read_or_write or (propagate and ref_access))
        if k in points and at in suspensions and not any(
            n['kind'] in points and site(n) == at for child in kids for n in nodes(child)
        ):
            suspend(at, held, borrowed)

    control = {'For', 'CXXForRange', 'While', 'Do', 'Switch', 'CXXTry', 'SEHTry', 'IndirectGoto', 'Label'}

    def scoped_decls(node):
        if node['kind'] in ('Decl', 'DeclStmt'):
            return (address(c) for c in parts(node) if c['kind'] == 'Var')
        return ()

    def forget_decls(node, held, borrowed):
        for ident in scoped_decls(node):
            held.pop(ident, None)
            borrowed.pop(ident, None)

    def stmt(node, held, borrowed):
        k, at = node['kind'], site(node)
        if k == 'Compound':
            reachable = sequence(node, held, borrowed)
            for child in parts(node):
                forget_decls(child, held, borrowed)
            return reachable
        if k == 'Do' and at in suspensions:
            suspend(at, held, borrowed)
            return True
        if k == 'If':
            kids = parts(node)
            arc = node.get('arcana', '')
            if not (' has_var' in arc or ' has_init' in arc or ' constexpr' in arc) and len(kids) in (2, 3):
                expr(kids[0], held, borrowed)
                left, lb = held.copy(), borrowed.copy()
                right, rb = held.copy(), borrowed.copy()
                a = stmt(kids[1], left, lb)
                b = stmt(kids[2], right, rb) if len(kids) == 3 else True
                if not a and not b:
                    return False
                forget_decls(kids[1], left, lb)
                if len(kids) == 3:
                    forget_decls(kids[2], right, rb)
                for state, x, y in ((held, left, right), (borrowed, lb, rb)):
                    state.clear()
                    for ident in sorted(x.keys() | y.keys()):
                        if a and b and (ident not in x or ident not in y or x[ident] != y[ident]):
                            gap(at, 'thread state differs at branch join')
                        elif ident in (x if a else y):
                            state[ident] = (x if a else y)[ident]
                return True
        if k in control or k == 'If':
            obscure(node, held, borrowed, 'thread state in unsupported control flow')
            return True
        expr(node, held, borrowed)
        return peel(node)['kind'] not in ('Return', 'Coreturn', 'Break', 'Continue', 'CXXThrow')

    def sequence(node, held, borrowed):
        for child in parts(node):
            if not stmt(child, held, borrowed):
                return False
        return True

    if jumps:
        _, _, possible = hits(block)
        if possible:
            gap(start, 'thread state in a body with jumps')
        return
    sequence(block, {}, {})


_TASK_OP_TYPE = re.compile(r'(?:const )?bbt::co::detail::AsyncOperation<.*>')
_TASK_STD_TYPE = r'(?:const )?std::(?:__\w+::)*'
_TASK_STRING_TYPE = re.compile(_TASK_STD_TYPE + r'(?:string|basic_string<char(?:,.*)?>)(?: const)?')
_TASK_VIEW_TYPE = re.compile(_TASK_STD_TYPE + r'(?:string_view|basic_string_view<char(?:,.*)?>)(?: const)?')
_TASK_REF_TYPE = re.compile(_TASK_STD_TYPE + r'reference_wrapper<.*>(?: const)?')
_TASK_POINTER_TYPE = re.compile(r'[^()]+\s\*(?: const)?')
_TASK_STORAGE = re.compile(r'\b(?:static|extern|tls(?:_\w+)?)\b')
_TASK_CAPTURE_DEFAULT = re.compile(r'\[(?:\s|/\*.*?\*/|//[^\n]*\n)*([&=])(?:\s|/\*.*?\*/|//[^\n]*\n)*[,\]]', re.S)
_TASK_WRAPPERS = {'Paren', 'ExprWithCleanups', 'MaterializeTemporary', 'CXXBindTemporary', 'ImplicitCast'}
_TASK_UNEVALUATED = {'UnaryExprOrTypeTrait', 'CXXNoexcept', 'CXXDefaultArg', 'CXXDefaultInit', 'TypeTrait', 'Requires'}
_TASK_BRANCHES = {'If', 'Switch', 'For', 'CXXForRange', 'While', 'Do', 'ConditionalOperator',
                  'BinaryConditionalOperator', 'Goto', 'IndirectGoto', 'Label'}
# A payload is (proven borrowed declarations/sites, whether something remains unresolved).
_TASK_SAFE = (), False
_TASK_UNKNOWN = (), True


def check_task_flow(g, path, caller, block):
    """Check one execution context using the collector's already validated task events."""
    if g.task_events:
        _TaskFlow(g, path, caller).visit(block)


class _TaskFlow:
    def __init__(self, graph, path, caller):
        self.graph = graph
        self.path = path
        self.caller = caller
        self.text = graph.ctx.sources[path]
        self.locals = {}
        self.handles = {}
        self.operations = {}
        self.first = {}
        self.uncertain_first = set()
        self.binds = {}

    def event(self, node):
        return self.graph.task_events.get(id(node))

    def site(self, node):
        start = node.get('range', {}).get('start')
        if start is not None:
            return self.path, start['line'] + 1, start['character'] + 1
        return None

    def gap(self, node, reason):
        self.graph.gap(self.site(node) or (self.path, 1, 1), reason, self.caller)

    @staticmethod
    def typed(node, pattern):
        return any(pattern.fullmatch(t) for t in types(node))

    @staticmethod
    def parts(node):
        if (node.get('role') in ('type', 'specifier', 'attribute')
                or node['kind'] in _TASK_UNEVALUATED | {'CXXRecord', 'Record'} or function(node)):
            return ()
        if node['kind'] == 'Lambda':
            return tuple(c for c in children(node) if c['kind'] != 'Compound')
        return children(node)

    def nodes(self, node):
        yield node
        for child in self.parts(node):
            yield from self.nodes(child)

    @staticmethod
    def init(node):
        return next((c for c in children(node) if c.get('role') == 'expression'), None)

    @staticmethod
    def std_call(node):
        ref = call_ref(node)
        if not ref or ref['kind'] != 'DeclRef':
            return None
        qualifier = ref.get('arcana', '').partition('NestedNameSpecifier')[2].split(' (FunctionTemplate', 1)[0]
        if re.fullmatch(r" Namespace 0x[0-9a-f]+ 'std'\n?(?:`-NestedNameSpecifier Global\n?)?", qualifier):
            return ref.get('detail')
        return None

    def unwrap(self, node, *, move=False, construct=False):
        while node is not None:
            kind, parts = node['kind'], children(node)
            if len(parts) == 1 and (kind in _TASK_WRAPPERS or (construct and kind == 'CXXConstruct')):
                node = parts[0]
            elif kind in ('CXXFunctionalCast', 'CXXStaticCast') and node.get('detail') in ('NoOp', 'ConstructorConversion'):
                node = self.init(node)
            elif move and kind == 'Call' and len(parts) == 2 and self.std_call(node) == 'move':
                node = parts[1]
            else:
                break
        return node

    def key(self, node):
        node = self.unwrap(node, move=True)
        return reference(node) if node is not None and node['kind'] == 'DeclRef' else None

    def function_address(self, node):
        if node['kind'] == 'UnaryOperator' and node.get('detail') == '&' and children(node):
            node = self.unwrap(children(node)[0])
        return node['kind'] == 'DeclRef' and re.search(r'\bFunction 0x[0-9a-f]+ ', node.get('arcana', ''))

    @staticmethod
    def storage(node):
        return bool(_TASK_STORAGE.search(node.get('arcana', '').split("'", 1)[-1].rsplit("'", 1)[-1]))

    def local_source(self, expr, capture):
        decl = self.locals.get(self.key(expr))
        if decl is None:
            return _TASK_UNKNOWN
        if self.storage(decl):
            return _TASK_SAFE
        if any(t.rstrip().endswith('&') for t in types(decl)):
            owner = self.init(decl)
            return self.local_source(owner, capture) if owner is not None and self.key(owner) != address(decl) else _TASK_UNKNOWN
        return self.witness(decl, capture)

    def witness(self, decl, capture):
        origin, site = self.site(decl), self.site(capture)
        return (((decl['detail'], origin, site),), False) if origin and site else _TASK_UNKNOWN

    @staticmethod
    def combine(payloads):
        facts, unknown = [], False
        for proof, missing in payloads:
            facts.extend(proof)
            unknown |= missing
        return tuple(facts), unknown

    def handle(self, expr, capture):
        """Follow only explicit handle copies and direct string/ref/address sources."""
        node = self.unwrap(expr, move=True)
        if node is None:
            return _TASK_UNKNOWN
        kind, parts = node['kind'], children(node)
        if kind == 'DeclRef':
            key = reference(node)
            decl = self.locals.get(key)
            if key not in self.handles and decl and any(t.rstrip().endswith('&') for t in types(decl)):
                return self.handle(self.init(decl), capture) if self.key(self.init(decl)) != key else _TASK_UNKNOWN
            # Keep the actual borrow site even when the view is later copied.
            return self.handles.get(key, _TASK_UNKNOWN)
        if kind in ('StringLiteral', 'CXXNullPtrLiteral', 'ImplicitValueInit', 'CXXScalarValueInit'):
            return _TASK_SAFE
        if kind == 'UnaryOperator' and node.get('detail') == '&' and len(parts) == 1:
            target = self.unwrap(parts[0])
            if self.function_address(target):
                return _TASK_SAFE
            return self.local_source(target, capture)
        if kind == 'Call' and len(parts) == 2 and self.std_call(node) in ('ref', 'cref'):
            return (self.handle(parts[1], capture) if self.typed(parts[1], _TASK_REF_TYPE)
                    else self.local_source(parts[1], capture))
        if kind == 'CXXMemberCall' and (ref := call_ref(node)) and children(ref):
            receiver = children(ref)[0]
            if self.typed(receiver, _TASK_STRING_TYPE) and ref.get('detail') in ('operator basic_string_view', 'data', 'c_str'):
                return self.local_source(receiver, capture)
        if kind in ('CXXConstruct', 'CXXTemporaryObject', 'InitList') and self.typed(node, _TASK_VIEW_TYPE):
            args = [c for c in parts if c.get('role') == 'expression' and c['kind'] != 'CXXDefaultArg']
            return self.handle(args[0], capture) if args else _TASK_SAFE
        if kind == 'CXXConstruct' and len(parts) == 1 and self.typed(node, _TASK_REF_TYPE):
            return self.handle(parts[0], capture)
        return _TASK_UNKNOWN

    def captures(self, node, *, macro_ref=False):
        payloads, explicit = [], set()
        for capture in self.parts(node):
            kind = capture['kind']
            if kind == 'Var':
                explicit.add(address(capture))
            else:
                explicit.add(self.key(self.unwrap(capture, construct=True)))
            if kind == 'DeclRef':  # Clang supplies a bare lvalue for an actual reference capture.
                payloads.append(self.local_source(capture, capture))
            elif kind == 'CXXThis':
                payloads.append(_TASK_UNKNOWN)
            elif kind == 'Var' and any(t.rstrip().endswith('&') for t in types(capture)):
                payloads.append(self.local_source(self.init(capture), capture))
            elif capture.get('role') == 'expression' or kind == 'Var':
                expr = self.init(capture) if kind == 'Var' else capture
                if expr is not None:
                    payloads.append(self.saved_arg(expr, capture))
        # Clangd can omit capture initializers without a spelled range. Recover only
        # capture-marked, evaluated references, not every name in the lambda body.
        span = node.get('range')
        match = _TASK_CAPTURE_DEFAULT.match(source_range(self.text, span)) if span else None
        default = '&' if macro_ref else match[1] if match else None
        if default and (block := body(node)):
            for ref in self.nodes(block):
                arcana = ref.get('arcana', '')
                if (ref['kind'] != 'DeclRef' or 'refers_to_enclosing_variable_or_capture' not in arcana
                        or 'non_odr_use' in arcana or (key := reference(ref)) in explicit):
                    continue
                explicit.add(key)
                payloads.append(self.local_source(ref, ref) if default == '&' else self.saved_arg(ref, ref))
        return self.combine(payloads)

    def saved_arg(self, arg, capture, *, callable_arg=False):
        node = self.unwrap(arg, move=True)
        if node is None:
            return _TASK_UNKNOWN
        if node['kind'] == 'Lambda':
            return self.captures(node)
        if callable_arg and self.function_address(node):
            return _TASK_SAFE
        if any(self.typed(arg, p) or self.typed(node, p) for p in (_TASK_VIEW_TYPE, _TASK_REF_TYPE, _TASK_POINTER_TYPE)):
            return self.handle(arg, capture)
        return _TASK_UNKNOWN if callable_arg else _TASK_SAFE

    def submit(self, node, payload):
        if 'C03' not in self.graph.ctx.checks:
            return
        proof, unknown = payload
        site = self.site(node)
        if not site or unknown:
            self.gap(node, 'detached capture or bound argument lifetime is unresolved')
        if site:
            for name, origin, capture in dict.fromkeys(proof):
                self.graph.emit('C03', site, name, [(name, origin), ('borrow', capture), ('submit', site)])

    def operation_payload(self, node):
        expr = self.unwrap(node, move=True)
        return self.binds.get(id(expr), _TASK_UNKNOWN)

    def consume(self, node, event):
        parts, ref = children(node), call_ref(node)
        target = (next(iter(children(ref)), None) if event == 'run' and ref else
                  parts[-1] if event == 'fire' and len(parts) >= 2 else None)
        key, site = self.key(target), self.site(node)
        if not site:
            self.gap(node, 'operation consumption has no source location')
        elif key in self.operations:
            if key in self.uncertain_first:
                self.uncertain_first.remove(key)
                self.gap(node, 'earlier consumption could not be carried through an intervening use')
            first = self.first.setdefault(key, site)
            if first != site:
                decl = self.locals[key]
                name = decl['detail']
                self.graph.emit('C04', site, name, [(name, self.site(decl) or first), ('first consume', first),
                                                    ('second consume', site)])
            elif event == 'fire':
                self.submit(node, self.operations[key])
        elif self.event(self.unwrap(target, move=True)) == 'bind':
            if event == 'fire':
                self.submit(node, self.operation_payload(target))
        else:
            self.gap(node, 'operation receiver is not a direct local or direct bind')

    def forget(self, key):
        if key in self.operations:
            self.operations[key] = _TASK_UNKNOWN
            if self.first.pop(key, None) is not None:
                self.uncertain_first.add(key)
        handle = self.handle_key(key)
        if handle in self.handles:
            self.handles[handle] = _TASK_UNKNOWN

    def handle_key(self, key):
        decl = self.locals.get(key)
        if decl and any(t.rstrip().endswith('&') for t in types(decl)):
            return self.key(self.init(decl))
        return key

    def non_linear(self, node):
        for item in self.nodes(node):
            if self.event(item) in ('entry', 'run', 'fire'):
                self.gap(item, 'task flow crosses unsupported control flow or evaluation order')
            if item['kind'] == 'DeclRef':
                self.forget(reference(item))

    def update(self, key, rhs):
        if key in self.operations:
            expr = self.unwrap(rhs, move=True)
            if self.event(expr) == 'bind':
                self.first.pop(key, None)
                self.uncertain_first.discard(key)
                self.operations[key] = self.operation_payload(rhs)
            else:
                self.forget(key)
                self.forget(self.key(rhs))
        handle = self.handle_key(key)
        if handle in self.handles:
            self.handles[handle] = self.handle(rhs, rhs)

    def visit(self, node):
        kind, event = node['kind'], self.event(node)
        parts = self.parts(node)
        ref = call_ref(node)
        op = node.get('detail') if kind == 'BinaryOperator' else ref and ref.get('detail')
        if kind in _TASK_BRANCHES or op in ('&&', '||'):
            self.non_linear(node)
            return
        if kind == 'CXXTry' and parts:
            self.visit(parts[0])  # The try body is entered before any handler.
            for part in parts:
                if part is parts[0]:
                    for item in self.nodes(part):
                        if item['kind'] == 'DeclRef':
                            self.forget(reference(item))
                else:
                    self.non_linear(part)
            return
        unordered = ref or (kind == 'BinaryOperator' and op not in (',', '='))
        if unordered and sum(any(self.event(item) for item in self.nodes(c)) for c in parts) > 1:
            self.non_linear(node)
            return
        for child in parts:
            self.visit(child)
            if kind == 'Compound' and child['kind'] in ('Return', 'Coreturn', 'CXXThrow', 'Break', 'Continue'):
                break
        if kind == 'Var' and node.get('detail'):
            key = address(node)
            self.locals[key] = node
            if self.typed(node, _TASK_OP_TYPE) and not self.storage(node):
                self.operations[key] = self.operation_payload(self.init(node))
            elif any(t.rstrip().endswith('&') for t in types(node)):
                source = self.key(self.init(node))
                if source in self.operations:
                    self.forget(source)
            elif any(self.typed(node, p) for p in (_TASK_VIEW_TYPE, _TASK_REF_TYPE, _TASK_POINTER_TYPE)):
                self.handles[key] = self.handle(self.init(node), node)
        if event == 'entry':
            index = self.graph.task_operands[id(node)]
            operand = self.unwrap(parts[index], construct=True) if index < len(parts) else None
            if operand is not None and operand['kind'] == 'Lambda':
                span = node.get('range')
                macro_ref = bool(span and re.match(r'bbtco_ref\b', source_range(self.text, span)))
                self.submit(node, self.captures(operand, macro_ref=macro_ref))
            else:
                self.gap(node, 'detached entry is not a direct lambda')
        elif event == 'bind':
            self.binds[id(node)] = self.combine(self.saved_arg(c, c, callable_arg=i == 0) for i, c in enumerate(parts[1:]))
        elif event in ('run', 'fire'):
            self.consume(node, event)
        elif op in ('=', 'operator=') and len(parts) >= 2:
            if kind == 'CXXMemberCall' and ref:
                receiver = next(iter(children(ref)), None)
            else:
                receiver = parts[-2]
            self.update(self.key(receiver), parts[-1])
        elif ref and self.std_call(node) not in ('move', 'ref', 'cref'):
            # A non-modelled call taking an operation or handle can change its state.
            for arg in parts[1:]:
                self.forget(self.key(arg))
        elif kind in ('CXXConstruct', 'CXXTemporaryObject') and self.typed(node, _TASK_OP_TYPE):
            for arg in parts:
                self.forget(self.key(arg))
        elif kind == 'UnaryOperator' and node.get('detail') == '&' and parts:
            key = self.key(parts[0])
            if key in self.operations:
                self.forget(key)


CO, NATIVE = 1, 2
BOTH = CO | NATIVE
CO_TYPE = 'bbt::co::CoRuntimeOnly'
DOMAIN_ATTRS = {
    'bbt_co_domain_only': ('bbt.domain.co_only', CO),
    'bbt_co_native_only': ('bbt.domain.native_only', NATIVE),
    'bbt_co_async': ('bbt.may_suspend', CO),
}
NATIVE_ENTRIES = {'main', 'setup_runtime', 'bbtco_main_thread_hook', 'bbtco_main_host_hook'}
CALL_KINDS = {'Call', 'CXXMemberCall', 'CXXOperatorCall'}
CONSTRUCT_KINDS = {'CXXConstruct', 'CXXTemporaryObject'}
SMART_POINTER = re.compile(r'^(?:const )?std::(?:__\w+::)*(?:unique_ptr|shared_ptr|weak_ptr)<')
ERASURE_TYPE = re.compile(r'^(?:const )?std::(?:__\w+::)*(?:function<|any\b|promise<|(?:shared_)?future<)')
CALLABLE_ERASURE = re.compile(r'\bstd::(?:__\w+::)*(?:(?:move_only_|copyable_)?function|function_ref|any)\b')
PLAIN_TYPE = re.compile(r'(?:(?:const|volatile|unsigned|signed|short|long)\s+)*(?:bool|char(?:8_t|16_t|32_t)?|'
                        r'wchar_t|int|short|long|float|double|void|std::nullptr_t|std::byte)\b')
THREAD_TYPE = re.compile(r'std::(?:__\w+::)*j?thread')
TYPE_NAMES = re.compile(r'(?<![\w:])(?:::)?[A-Za-z_]\w*(?:::[A-Za-z_]\w*)*')
AST_TYPE = re.compile(r"'([^'\n]+)'(?::'([^'\n]+)')?")
OVERRIDES = re.compile(r"(0x[0-9a-f]+) ([^\s]+) '[^']+'")
DEFAULT_ARG = 'CXXDefaultArg'
DEFAULT_INIT = {'CXXDefaultInit', 'CXXDefaultInitExpr'}


def canonical_type(node):
    match = AST_TYPE.search(node.get('arcana', ''))
    return (match[2] or match[1]).removeprefix('::') if match else ''


def domain_exprs(node):
    return tuple(c for c in children(node) if c.get('role') == 'expression' and c['kind'] != DEFAULT_ARG)


def constructor_signature(ty):
    return ty.split(' noexcept', 1)[0] if ty.startswith('void (') else ''


def sccs(outgoing, vertices):
    """Iterative Tarjan; components are yielded with their callees already closed."""
    indices, low, open_nodes, opened = {}, {}, [], set()

    def enter(node):
        indices[node] = low[node] = len(indices)
        open_nodes.append(node)
        opened.add(node)
        return node, iter(e.target for e in outgoing.get(node, ()))

    for vertex in sorted(vertices):
        if vertex in indices:
            continue
        frames = [enter(vertex)]
        while frames:
            node, edges = frames[-1]
            target = next(edges, None)
            if target is not None:
                if target not in indices:
                    frames.append(enter(target))
                elif target in opened:
                    low[node] = min(low[node], indices[target])
                continue
            frames.pop()
            if frames:
                parent = frames[-1][0]
                low[parent] = min(low[parent], low[node])
            if low[node] == indices[node]:
                component = []
                while True:
                    member = open_nodes.pop()
                    opened.remove(member)
                    component.append(member)
                    if member == node:
                        break
                yield component


@dataclass(frozen=True)
class DomainDecl:
    site: tuple
    owner: str
    signature: tuple
    scope: str
    declared: int
    async_marked: bool
    defined: bool
    public: bool
    exported: bool
    overrides: tuple


@dataclass(frozen=True)
class DomainMember:
    name: str
    ty: str
    default: str | None


@dataclass(frozen=True)
class DomainLayout:
    members: tuple
    aggregate: bool
    union: bool
    has_user_ctor: bool = False


@dataclass(frozen=True)
class DomainConstructor:
    uid: str
    site: tuple
    defined: bool
    uses_defaults: bool
    overridden: frozenset


class DomainGraph:
    def __init__(self, graph):
        self.graph = graph
        self.gaps = set()
        self.decls = defaultdict(list)
        self.records = defaultdict(set)
        self.co_types = {CO_TYPE}
        self.roots = defaultdict(dict)
        self.seeds = {CO: {}, NATIVE: {}}
        self.async_seeds = set()
        self.outgoing = defaultdict(list)
        self.incoming = defaultdict(list)
        self.indirect = []
        self.external = []
        self.inspected = set()
        # Collect typed operations first. Header ASTs may arrive after their users.
        self.operations = []
        self.storage = []
        self.upcasts = []
        self.payloads = []
        self.stored_values = defaultdict(list)
        self.returned_values = defaultdict(list)
        self.callable_records = set()
        self.plain_records = set()
        self.defaults = {}
        self.default_uses = []
        self.layouts = {}
        self.constructors = defaultdict(dict)
        self.constructor_uses = []
        self.aggregate_uses = []

    def gap(self, site, detail):
        file, line, col = site
        self.gaps.add(f'{file}:{line}:{col}: {detail}')

    def edge(self, caller, target, site):
        edge = Call(caller, target, site, None)
        self.outgoing[caller].append(edge)
        self.incoming[target].append(edge)

    def seed(self, uid, mask, site, *, async_only=False):
        for bit, seeds in self.seeds.items():
            if mask & bit:
                seeds.setdefault(uid, site)
        if mask & CO:
            if async_only:
                self.async_seeds.add(uid)
            else:
                self.async_seeds.discard(uid)

    def anchor(self, caller, label, origin, site, bit, *, async_only=False):
        uid = f'{label}:{origin!r}'
        self.graph.names[uid] = label
        self.seed(uid, bit, origin, async_only=async_only)
        self.edge(caller, uid, site)

    def type_name(self, name, scope):
        if name in self.records or name in self.co_types:
            return name
        while scope:
            candidate = scope + '::' + name
            if candidate in self.records or candidate in self.co_types:
                return candidate
            scope = scope.rpartition('::')[0]
        return name

    def restricted(self, ty, scope):
        if 'bbt::co::detail::AsyncOperation<' in ty and re.search(r',\s*false\s*>', ty):
            return True
        if ty.startswith(('(lambda at ', 'const (lambda at ')):
            return False
        return any(self.type_name(m[0].removeprefix('::'), scope) in self.co_types for m in TYPE_NAMES.finditer(ty))

    def close_types(self):
        derived = defaultdict(set)
        for name, bases in self.records.items():
            for base in bases:
                derived[self.type_name(base, name.rpartition('::')[0])].add(name)
        queue = deque(self.co_types)
        while queue:
            for name in sorted(derived[queue.popleft()] - self.co_types):
                self.co_types.add(name)
                queue.append(name)

    def shortest(self, seeds):
        # Keep predecessors, not whole path copies at every vertex.
        routes = dict.fromkeys(seeds)
        queue = deque(sorted(seeds, key=lambda uid: (seeds[uid], uid)))
        while queue:
            target = queue.popleft()
            for edge in self.incoming.get(target, ()):
                if edge.caller not in routes:
                    routes[edge.caller] = edge
                    queue.append(edge.caller)
        return routes

    def witness(self, uid, bit, routes):
        path = []
        while edge := routes[bit][uid]:
            path.append((uid, edge.site))
            uid = edge.target
        return path + [(uid, self.seeds[bit][uid])]

    def finish(self):
        emit = self.graph.emit
        self.close_types()
        self.connect_initializers()
        for uid, declarations in self.decls.items():
            for d in declarations:
                member = d.owner in self.co_types
                if d.declared & NATIVE and member:
                    emit('D03', d.site, uid, [(uid, d.site)])
                self.seed(uid, d.declared | (CO if member or d.async_marked else 0), d.site,
                          async_only=d.async_marked and not (member or d.declared & CO))
                if d.declared & NATIVE or member or d.declared & CO or d.async_marked:
                    for bit in (CO, NATIVE):
                        if (d.declared | (CO if member or d.async_marked else 0)) & bit:
                            self.roots[uid].setdefault(bit, d.site)
        for uid, label, site, candidates, scope in self.operations:
            if any(self.restricted(t, scope) for t in candidates):
                self.anchor(uid, label, site, site, CO)
        for uid, declarations in self.decls.items():
            for d in declarations:
                if d.owner in self.co_types and any(
                        not (self.type_name(owner, d.scope) in self.co_types or target in self.seeds[CO])
                        for target, owner in d.overrides):
                    emit('D03', d.site, uid, [(uid, d.site)])
                if d.public and uid not in self.seeds[CO] and CO not in self.roots.get(uid, {}) and any(
                        self.restricted(t, d.scope) for t in d.signature):
                    emit('D04', d.site, uid, [(uid, d.site)])
        for label, site, ty, scope, owner in self.storage:
            if owner not in self.co_types and self.restricted(ty, scope):
                emit('D04', site, label, [(label, site)])
        for label, site, source, target, scope in self.upcasts:
            if self.restricted(source, scope) and not self.restricted(target, scope):
                emit('D03', site, label, [(source, site), (target, site)])

        required = {}
        vertices = self.decls.keys() | self.roots.keys() | self.outgoing.keys() | self.incoming.keys()
        for group in sccs(self.outgoing, vertices):
            mask = 0
            for uid in group:
                for bit, seeds in self.seeds.items():
                    if uid in seeds:
                        mask |= bit
                for edge in self.outgoing.get(uid, ()):
                    mask |= required.get(edge.target, 0)
            required.update(dict.fromkeys(group, mask))
        routes = {bit: self.shortest(seeds) for bit, seeds in self.seeds.items()}
        non_async = self.shortest({u: s for u, s in self.seeds[CO].items() if u not in self.async_seeds})

        for uid, mask in sorted(required.items()):
            entries = self.roots.get(uid, {})
            wrong = [b for b, opposite in ((CO, NATIVE), (NATIVE, CO)) if mask & b and opposite in entries]
            if wrong:
                for bit in wrong:
                    path = self.witness(uid, bit, routes)
                    entry = entries[NATIVE if bit == CO else CO]
                    emit('D01', path[0][1], uid, [(uid, entry)] + path)
            elif mask == CO | NATIVE and self.outgoing.get(uid):
                path = self.witness(uid, CO, routes) + self.witness(uid, NATIVE, routes)
                d = next((d for d in self.decls.get(uid, ()) if d.defined), None)
                emit('D01', d.site if d else path[0][1], uid, path)

        for uid, declarations in self.decls.items():
            mask = required[uid]
            for d in (d for d in declarations if d.defined):
                for other in declarations:
                    if d.declared != other.declared:
                        emit('D02', d.site, uid, [(uid, d.site), (uid, other.site)])
                if (d.owner in self.co_types or mask not in (CO, NATIVE)
                        or not (d.exported or any(x.exported for x in declarations))
                        or uid in self.graph.entries or self.graph.names[uid] in NATIVE_ENTRIES):
                    continue
                # An explicit async disagreement belongs to A04, not inferred D02.
                if any(d.async_marked != other.async_marked for other in declarations):
                    continue
                # A01 already reports this same missing contract for suspension-only
                # inference. Keep its legacy diagnostic and evidence in combined runs.
                if mask == CO and uid not in non_async and ('A01', d.site) in self.graph.seen:
                    continue
                for other in declarations:
                    if other.exported and not (other.declared or other.async_marked):
                        emit('D02', other.site, uid, [(uid, other.site)] + self.witness(uid, mask, routes))

        checked = self.checked_contexts(required)
        # Any selected legacy rule can carry A07 coverage gaps.
        reported = self.graph.indirect_call_gaps if self.graph.ctx.checks - DOMAIN_RULES else set()
        for uid, site, why in self.indirect:
            if uid in checked and site not in reported:
                self.gap(site, why)
        for uid, site, uri in self.external:
            if uid in checked and uri not in self.inspected:
                self.gap(site, 'declaration or type was not inspected: ' + uri)
        for file in sorted(self.graph.ctx.partial):
            self.gap((file, 1, 1), 'missing compilation command or usable AST')
        self.check_payloads()

    def checked_contexts(self, required):
        checked = {uid for uid, mask in required.items() if mask} | self.roots.keys()
        queue = deque(checked)
        while queue:
            for edge in self.outgoing.get(queue.popleft(), ()):
                if edge.target not in checked:
                    checked.add(edge.target)
                    queue.append(edge.target)
        return checked

    def connect_initializers(self):
        # clangd may expose only the written initializer list. Track which
        # layouts can transitively run a default before resolving use sites.
        affected = {name for name, layout in self.layouts.items() if any(m.default for m in layout.members)}
        parents = defaultdict(set)
        for name, layout in self.layouts.items():
            for m in layout.members:
                parents[self.member_type(m.ty, name)].add(name)
        queue = deque(affected)
        while queue:
            for parent in sorted(parents[queue.popleft()] - affected):
                affected.add(parent)
                queue.append(parent)

        for caller, target, index, site in self.default_uses:
            if default := self.defaults.get((target, index)):
                self.edge(caller, default, site)
            else:
                self.indirect.append((caller, site, f'no inspected default argument for parameter {index + 1}'))

        for owner in sorted(affected):
            layout = self.layouts[owner]
            for ctor in self.constructors.get(owner, {}).values():
                if not ctor.defined or not ctor.uses_defaults:
                    continue
                omitted = [m for m in layout.members if m.name not in ctor.overridden]
                if layout.union:
                    omitted = [] if ctor.overridden else [m for m in omitted if m.default]
                self.connect_members(ctor.uid, ctor.site, owner, omitted, affected, aggregate=False)

        for caller, ty, scope, signature, site, indexes in self.constructor_uses:
            owner = self.type_name(ty, scope)
            ctor = self.constructors.get(owner, {}).get(signature)
            if ctor:
                self.edge(caller, ctor.uid, site)
            if owner in affected and (not ctor or not ctor.defined):
                if (not ctor and signature in ('', 'void ()') and owner in self.layouts
                        and not self.layouts[owner].has_user_ctor):
                    layout = self.layouts[owner]
                    omitted = [m for m in layout.members if m.default] if layout.union else list(layout.members)
                    self.connect_members(caller, site, owner, omitted, affected, aggregate=False)
                else:
                    self.gap(site, f'cannot prove default member initialization for {owner}')
            for index in indexes:
                if ctor and (default := self.defaults.get((ctor.uid, index))):
                    self.edge(caller, default, site)
                elif owner in self.layouts:
                    self.indirect.append((caller, site, f'no inspected constructor default argument for {owner}'))

        for caller, ty, scope, site, args in self.aggregate_uses:
            owner = self.type_name(ty, scope)
            if owner not in affected:
                if any(kind in DEFAULT_INIT for kind, _ in args):
                    self.indirect.append((caller, site, f'cannot resolve aggregate default initializer for {ty}'))
                continue
            layout = self.layouts[owner]
            if layout.union:
                omitted = [m for m in layout.members if m.default] if not args else []
            else:
                omitted = self.omitted_aggregate_members(layout.members, owner, args)
            if omitted is None:
                self.gap(site, f'cannot map aggregate default initializers for {owner}')
            else:
                self.connect_members(caller, site, owner, omitted, affected, aggregate=True)

    def member_type(self, ty, scope):
        raw = re.sub(r'^(?:(?:const|volatile)\s+)+|(?:\s*\[\d*\])+$', '', ty)
        return self.type_name(raw, scope)

    def omitted_aggregate_members(self, members, scope, args):
        if len(args) > len(members):
            return None
        omitted = list(members[len(args):])
        for member, (kind, ty) in zip(members, args):
            if kind in DEFAULT_INIT:
                omitted.append(member)
            elif kind == 'DesignatedInit':
                return None
            elif kind != 'InitList' and (
                    '[' in member.ty or self.member_type(member.ty, scope) in self.layouts
            ) and ty != member.ty:
                # Brace elision can make a member consume several clauses.
                return None
        return omitted

    def connect_members(self, caller, site, owner, members, affected, *, aggregate):
        pending = [(owner, member) for member in members]
        expanded = {owner}
        while pending:
            owner, member = pending.pop()
            if member.default:
                self.edge(caller, member.default, site)
            elif (ty := self.member_type(member.ty, owner)) in affected:
                layout = self.layouts[ty]
                ctor = self.constructors.get(ty, {}).get('void ()')
                if not layout.has_user_ctor and not ctor:
                    if ty not in expanded:
                        expanded.add(ty)
                        pending.extend((ty, m) for m in layout.members if m.default or not layout.union)
                elif ctor and ctor.defined:
                    self.edge(caller, ctor.uid, site)
                else:
                    self.indirect.append((caller, site, f'cannot prove implicit initialization of {member.name} in {owner}'))

    def check_payloads(self):
        for label, site, payload in self.payloads:
            pending, seen, unknown = list(payload), set(), set()
            while pending:
                ty, scope, origin, slot, kind = pending.pop()
                if self.restricted(ty, scope):
                    self.graph.emit('D05', site, label, [(ty, origin), (label, site)])
                    break
                values = self.returned_values if kind == 'return' else self.stored_values
                evidence = values.get(slot)
                # A return summary can prove an escape, but not that a particular
                # returned callable has unrestricted ownership at the call site.
                if kind == 'return' or (kind != 'known' and not evidence):
                    if self.opaque_payload(ty, scope):
                        unknown.add(ty or '<unknown>')
                if evidence and (kind, slot) not in seen:
                    seen.add((kind, slot))
                    pending.extend(evidence)
            else:
                for ty in sorted(unknown):
                    self.gap(site, f'cannot prove captured payload ownership at {label}: {ty}')

    SAFE_STD_PREFIXES = (
        'std::basic_string<', 'std::string', 'std::string_view', 'std::basic_string_view<',
        'std::mutex', 'std::recursive_mutex', 'std::shared_mutex', 'std::condition_variable',
        'std::atomic<', 'std::atomic_', 'std::chrono::', 'std::error_code', 'std::exception_ptr',
        'std::thread::id', 'std::size_t', 'std::ptrdiff_t', 'std::uint', 'std::int',
        'bbt::co::sync::Chan<', 'bbt::co::sync::CoWaiter',
        'bbt::co::sync::CoSignal', 'bbt::co::sync::CoMutex', 'bbt::co::sync::CoCond',
    )
    SAFE_CONTAINERS = re.compile(
        r'^(?:std::(?:__\w+::)*)?(?:vector|deque|list|optional|variant|set|unordered_set|pair|tuple|map|unordered_map|array|enable_shared_from_this)<(.*)>$'
    )

    @staticmethod
    def _split_template_args(inner):
        args, depth, start = [], 0, 0
        for i, ch in enumerate(inner):
            if ch == '<':
                depth += 1
            elif ch == '>':
                depth -= 1
            elif ch == ',' and depth == 0:
                args.append(inner[start:i].strip())
                start = i + 1
        if tail := inner[start:].strip():
            args.append(tail)
        return args

    def opaque_payload(self, ty, scope, _seen=None):
        if not ty or '(lambda at ' in ty or CALLABLE_ERASURE.search(ty) or re.search(r'\(\s*[*&]', ty):
            return True
        raw = re.sub(r'^(?:(?:const|volatile)\s+)+|[\s*&]+$', '', ty)
        raw = re.sub(r'\[\d*\]$', '', raw).strip()
        if not raw:
            return True
        name = self.type_name(raw, scope)
        if name in self.callable_records:
            return True
        if name in self.plain_records or PLAIN_TYPE.fullmatch(raw):
            return False
        norm = re.sub(r'\bstd::__\w+::', 'std::', raw)
        if any(norm == p or norm.startswith(p) for p in self.SAFE_STD_PREFIXES):
            return False
        if SMART_POINTER.match(raw):
            inner = raw[raw.index('<') + 1:raw.rfind('>')]
            return self.opaque_payload(inner, scope, _seen)
        if m := self.SAFE_CONTAINERS.match(norm):
            args = self._split_template_args(m[1])
            return any(self.opaque_payload(a, scope, _seen) for a in args if a and not a.isdigit() and 'allocator<' not in a and 'less<' not in a and 'hash<' not in a and 'equal_to<' not in a)
        if name in self.layouts:
            seen = set() if _seen is None else _seen
            if name in seen:
                return False
            if self.restricted(name, scope):
                return True
            seen.add(name)
            layout = self.layouts[name]
            return any(self.opaque_payload(member.ty, name, seen) for member in layout.members)
        return True


class DomainCollector:
    """Convert one live clangd document into stable call, type, and boundary evidence."""

    def __init__(self, collector):
        self.c = collector
        self.g = collector.graph.domains
        self.path = collector.path
        self.uri = (collector.root / self.path).as_uri()
        self.ids = dict(collector.ids)
        self.records = {}
        self.lambdas = {}
        self.variables = set()
        self.initializers = {}
        self.modified = set()
        self.functions = []
        self.globals = []
        self.field_defaults = []
        self.pinned = collector.graph.pinned

    def site_at(self, pos):
        return self.path, pos['line'] + 1, pos['character'] + 1

    def collect(self, tree, links):
        self.g.inspected.add(self.uri)
        for link in links:
            target = link.get('target', '')
            spelled = source_range(self.c.text, link['range']).strip('<>"')
            for header, uri in self.pinned.items():
                if (spelled == header or unquote(urlsplit(target).path).endswith('/' + header)) and target != uri:
                    self.g.gap(self.site_at(link['range']['start']), 'untrusted header: ' + header)
        self.index(tree)
        for init, uid, scope, site in self.field_defaults:
            self.visit(init, uid, scope, at=site)
        for node, scope, owner, public, uid, pos in self.functions:
            self.declare(node, scope, owner, public, uid, pos)
        for node, scope, owner in self.globals:
            self.variable(node, scope, owner, static=True)
            if init := _TaskFlow.init(node):
                uid = self.context(node.get('detail', 'initializer'), self.c.site(node))
                self.g.roots[uid][NATIVE] = self.c.site(node)
                self.visit(init, uid, scope, at=self.c.site(node))

    def context(self, label, site):
        uid = f'{label}:{site!r}'
        self.c.graph.names[uid] = label
        return uid

    def symbol(self, pos, name):
        infos = [i for i in self.c.lookup('symbolInfo', pos) or [] if i.get('name') == name and i.get('usr')]
        if len(infos) == 1:
            return infos[0]
        return {}

    def location(self, node):
        if not (span := node.get('range')):
            return None
        arc = node.get('arcana', '')
        name = node.get('detail') or (re.search(r" (~?\w+) '", arc) or ('', ''))[1]
        start, end = pos_key(span['start']), pos_key(span['end'])
        for label, pos in self.c.symbols:
            if label.rsplit('::', 1)[-1] == name and start <= pos_key(pos) < end:
                return pos
        return span['start']

    def verify_type(self, node):
        span = node.get('range')
        if not span:
            return
        start = len(self.c.prefix(span['start']))
        spelled = source_range(self.c.clean, span)
        for match in re.finditer(r'\bCoRuntimeOnly\b', spelled):
            pos = self.c.position(start + match.start())
            uri = (self.c.graph.header_root / CO_MARKER).as_uri()
            if not any(i.get('usr') == 'c:@N@bbt@N@co@S@CoRuntimeOnly'
                       and i.get('definitionRange', {}).get('uri') == uri
                       for i in self.c.lookup('symbolInfo', pos) or []):
                self.g.gap(self.site_at(pos), 'untrusted CoRuntimeOnly definition; use ' + CO_MARKER)

    def index(self, node, scope='', owner='', public=True, local=False):
        kind, name = node['kind'], node.get('detail', '')
        arc = node.get('arcana', '')
        if kind in _TASK_UNEVALUATED:
            return
        if kind == 'Namespace':
            scope = '::'.join(filter(None, (scope, name)))
        elif kind == 'CXXRecord' and name and ' implicit ' not in arc:
            self.verify_type({'range': {'start': self.location(node), 'end': self.c.position(
                len(self.c.prefix(self.location(node))) + len(name))}} if name == 'CoRuntimeOnly' and self.location(node) else {})
            qualified = name
            if 'range' in node:
                head = source_range(self.c.clean, node['range']).split('{', 1)[0]
                if match := re.search(r'((?:[A-Za-z_]\w*::)+)' + re.escape(name) + r'\b', head):
                    qualified = match[1] + name
            owner = scope = '::'.join(filter(None, (scope, qualified)))
            self.records[address(node)] = owner
            bases = self.g.records[owner]
            traits = arc.partition('DefinitionData ')[2].partition('\n')[0].split()
            if 'trivially_copyable' in traits:
                self.g.plain_records.add(owner)
            if any(c.get('detail') == 'operator()' for c in children(node)):
                self.g.callable_records.add(owner)
            public = bool(re.search(r'\bstruct ' + re.escape(name) + r'\b', arc))
            for base in (c for c in children(node) if c.get('role') == 'base'):
                ty = next(iter(children(base)), {})
                self.verify_type(ty)
                pos = self.callee_pos_for_type(ty)
                info = self.symbol(pos, ty.get('detail', '') or canonical_type(ty).rsplit('::', 1)[-1]) if pos else {}
                resolved = (info.get('containerName') or '') + info.get('name', '')
                base_name = canonical_type(ty)
                if (base_name == 'CoRuntimeOnly' or resolved == CO_TYPE) and pos and any(
                        i.get('definitionRange', {}).get('uri') == (self.c.graph.header_root / CO_MARKER).as_uri()
                        for i in self.c.lookup('symbolInfo', pos) or []):
                    base_name = CO_TYPE
                bases.add(resolved if info.get('usr', '').split('@')[-2:-1] == ['S'] else base_name)
            if ' definition ' in arc:
                self.layout(node, owner, 'aggregate' in traits, bool(re.search(r'\bunion ' + re.escape(name) + r'\b', arc)))
            for child in children(node):
                if child['kind'] == 'AccessSpec':
                    public = child.get('detail', '') == 'public' or child.get('arcana', '').endswith(' public')
                else:
                    self.index(child, scope, owner, public, local)
            return
        elif function(node):
            local = True
            uid, pos = self.ids.get(address(node)), self.location(node)
            if kind == 'CXXConstructor' and ' implicit ' in arc and owner and pos:
                self.constructor(node, owner, self.site_at(pos), defined=True, implicit=True)
            if ' implicit ' not in arc and pos:
                if not name:
                    name = (re.search(r" (~?\w+) '", arc) or ('', ''))[1]
                info = self.symbol(pos, name) if name else {}
                uid = uid or info.get('usr')
                if not uid and kind in ('CXXConstructor', 'CXXDestructor', 'CXXConversion'):
                    # The AST does not always expose a symbol name for a special member.
                    uid = self.context(name or kind, self.site_at(pos))
                enclosing = re.search(r'\bparent (0x[0-9a-f]+)', arc)
                owner = self.records.get(enclosing[1], owner) if enclosing else owner
                if not owner and kind != 'Function':
                    owner = (info.get('containerName') or '').removesuffix('::')
                if uid or name == 'main':
                    uid = uid or self.context(name, self.site_at(pos))
                    self.ids[address(node)] = uid
                    self.c.graph.names.setdefault(uid, name or kind)
                    self.functions.append((node, owner or scope, owner, public, uid, pos))
        elif kind == 'Lambda':
            site = self.c.site(node if node.get('range') else body(node) or node)
            self.lambdas[canonical_type(node)] = self.context('lambda', site)
            local = True
        elif kind in ('Var', 'ParmVar'):
            if key := address(node):
                self.variables.add(key)
            if kind == 'Var':
                if init := _TaskFlow.init(node):
                    self.initializers[key] = init
                if not local:
                    self.globals.append((node, scope, owner))
        elif kind == 'Field':
            self.variable(node, scope, owner, field=True)
        elif (node.get('role') == 'type' and kind in ('Record', 'Using')) or kind == 'Using':
            self.verify_type(node)
        for child in children(node):
            self.index(child, scope, owner, public, local)

    def layout(self, node, owner, aggregate, union):
        members = []
        for child in children(node):
            if child.get('role') == 'base':
                ty = canonical_type(next(iter(children(child)), {}))
                members.append(DomainMember(ty, ty, None))
            elif child['kind'] == 'Field' and child.get('detail') != '(anonymous)':
                name = child.get('detail', '')
                default = None
                if init := _TaskFlow.init(child):
                    site = self.c.site(child)
                    default = self.context(f'default member initializer {name}', site)
                    self.field_defaults.append((init, default, owner, site))
                members.append(DomainMember(name, canonical_type(child), default))
        has_user_ctor = any(
            child['kind'] == 'CXXConstructor' and ' implicit ' not in child.get('arcana', '')
            for child in children(node))
        self.g.layouts[owner] = DomainLayout(tuple(members), aggregate, union, has_user_ctor)

    def constructor(self, node, owner, site, *, defined, implicit=False):
        signature = constructor_signature(canonical_type(node))
        if not signature or not owner:
            return None
        label = f'{owner}::{owner.rsplit("::", 1)[-1]} {signature}'
        uid = f'constructor:{label}'
        self.c.graph.names[uid] = label
        inits = [c for c in children(node) if c.get('role') == 'constructor initializer']
        defaulted = implicit or ' default ' in node.get('arcana', '')
        overridden = frozenset(c.get('detail') or canonical_type(c) for c in inits
                               if not any(e['kind'] in DEFAULT_INIT for e in domain_exprs(c)))
        delegates = any(c['kind'] == 'DelegatingInitializer' for c in inits)
        ctor = DomainConstructor(uid, site, defined or defaulted, not delegates and (not defaulted or signature == 'void ()'),
                                 overridden)
        table = self.g.constructors[owner]
        if signature not in table or ctor.defined:
            table[signature] = ctor
        return uid

    def callee_pos_for_type(self, node):
        if span := node.get('range'):
            spelled = source_range(self.c.clean, span)
            if m := re.search(r'\b\w+\s*$', spelled):
                return self.c.position(len(self.c.prefix(span['start'])) + m.start())
        return None

    def annotations(self, node, pos):
        attrs = [c.get('arcana', '') for c in children(node) if c['kind'] == 'Annotate']
        prefix = re.search(r'[^;{}]*$', self.c.prefix(pos))
        declared, async_marked = 0, False
        for macro, (tag, bit) in DOMAIN_ATTRS.items():
            explicit = any(f'"{tag}"' in a and ' Inherited ' not in a for a in attrs)
            marker = list(re.finditer(r'\b' + macro + r'\b', prefix[0])) if prefix else []
            verified = False
            if marker:
                at = self.c.position(prefix.start() + marker[-1].start())
                verified = bool(self.c.trusted(at, macro))
                if not verified:
                    self.g.gap(self.site_at(at), 'untrusted annotation: ' + macro)
            if explicit != verified:
                self.g.gap(self.site_at(pos), 'cannot verify the source of ' + macro)
            if explicit and verified:
                if macro == 'bbt_co_async':
                    async_marked = True
                else:
                    declared |= bit
        return declared, async_marked

    def declare(self, node, scope, owner, public, uid, pos):
        arc = node.get('arcana', '')
        label = self.c.graph.names[uid]
        site = self.site_at(pos)
        start = node['range']['start']
        macro = self.c.token(start)
        if label == 'main' and macro.startswith('BBTCO_MAIN'):
            if not self.c.trusted(start, macro):
                self.g.gap(site, 'untrusted managed main: ' + macro)
            else:
                targets = {self.ids[reference(c)] for c in walk(node) if c['kind'] == 'DeclRef'
                           and c.get('detail') == 'bbtco_main' and reference(c) in self.ids}
                if len(targets) == 1:
                    self.g.roots[targets.pop()][CO] = site
                else:
                    self.g.gap(site, 'unresolved managed main')
                self.g.roots[uid][NATIVE] = site
                # The options factory runs on the native entry before submission.
                if block := body(node):
                    for c in self.evaluated(block):
                        if c['kind'] == 'Lambda':
                            self.visit(c, uid, scope, at=site, entry=NATIVE)
                return
        if not owner and not scope and label in NATIVE_ENTRIES:
            self.g.roots[uid][NATIVE] = site
        declared, async_marked = self.annotations(node, pos)
        block = next((c for c in children(node) if c['kind'] in ('Compound', 'CXXTry')), None)
        signature = tuple(canonical_type(c) for part in children(node) if part['kind'] == 'FunctionProto'
                          for c in children(part))
        overridden = tuple((self.ids.get(m[1]), m[2].rpartition('::')[0])
                           for m in OVERRIDES.finditer(arc.partition('Overrides:')[2]))
        decl = DomainDecl(site, owner, signature, scope, declared, async_marked, bool(block),
                          public and (bool(owner) or ' external-linkage' in arc),
                          ' external-linkage' in arc or self.path in self.c.graph.ctx.declarations, overridden)
        if decl not in self.g.decls[uid]:
            self.g.decls[uid].append(decl)
        default_owner = uid
        if node['kind'] == 'CXXConstructor':
            if ctor := self.constructor(node, owner, site, defined=bool(block)):
                default_owner = ctor
                self.g.edge(ctor, uid, site)
                if declared or async_marked:
                    self.g.edge(uid, ctor, site)
        params = (p for proto in children(node) if proto['kind'] == 'FunctionProto'
                  for p in children(proto) if p['kind'] == 'ParmVar')
        self.declare_defaults(params, default_owner, scope, site)
        for child in children(node):
            if child is block or child.get('role') == 'constructor initializer':
                self.visit(child, uid, scope, at=site)

    def declare_defaults(self, params, owner, scope, site):
        for index, param in enumerate(params):
            if init := _TaskFlow.init(param):
                default_site = self.c.site(init) if init.get('range') else site
                default = self.context(f'default argument {index + 1}', default_site)
                self.g.defaults[(owner, index)] = default
                self.visit(init, default, scope, at=default_site)

    def variable(self, node, scope, owner, *, static=False, field=False):
        ty, site = canonical_type(node), self.c.site(node)
        label = node.get('detail', 'storage')
        if static or field:
            self.g.storage.append((label, site, ty, scope, owner if field else ''))
        if init := _TaskFlow.init(node):
            payload = self.payload(init, scope, site)
            self.g.stored_values[(self.path, address(node))].extend(payload)
            if (static or field) and ERASURE_TYPE.match(ty):
                self.g.payloads.append((label, site, payload))

    def unwrap(self, node, *, closure=False):
        while node:
            kind, parts = node['kind'], domain_exprs(node)
            if len(parts) != 1:
                break
            if kind in _TASK_WRAPPERS | {'CXXFunctionalCast', 'CXXStaticCast'} or (
                    closure and kind in CONSTRUCT_KINDS and (
                        ERASURE_TYPE.match(canonical_type(node)) or CALLABLE_ERASURE.search(canonical_type(node))
                        or '(lambda at ' in canonical_type(node))):
                node = parts[0]
            else:
                break
        if node and node['kind'] == 'Call' and _TaskFlow.std_call(node) in ('move', 'forward', 'ref', 'cref'):
            parts = domain_exprs(node)
            if len(parts) == 2:
                return self.unwrap(parts[1], closure=closure)
        return node

    def payload(self, node, scope, at):
        if node is None:
            return []
        site = self.c.site(node) if node.get('range') else at
        ty = canonical_type(node)
        value = self.unwrap(node, closure=True)
        slot = self.slot(value)
        kind = 'value'
        if value['kind'] in CALL_KINDS:
            uid = self.ids.get(reference(call_ref(value) or {}))
            slot, kind = uid, 'return'
        elif value['kind'] == 'Lambda' or self.function_ref(value):
            kind = 'known'
        if value['kind'] == 'Var':  # init-capture (the declaration can also be referenced in the body)
            init = _TaskFlow.init(value)
            if init:
                return self.payload(init, scope, site)
        elif value['kind'] in ('ConditionalOperator', 'BinaryConditionalOperator'):
            return [(ty, scope, site, None, 'known'), *(
                item for arm in domain_exprs(value)[-2:] for item in self.payload(arm, scope, site))]
        payload = [(ty, scope, site, slot, kind)]
        if value is not node:
            payload.append((canonical_type(value), scope, site, slot, kind))
        if value['kind'] == 'Lambda':
            for capture in children(value):
                if capture['kind'] != 'ParmVar' and capture.get('role') in ('expression', 'declaration'):
                    payload.extend(self.payload(capture, scope, site))
            # clangd may omit implicit captures, including those needed only by a nested lambda.
            nodes = tuple(self.evaluated(value, descend_lambdas=True))
            local = {address(c) for c in nodes if c['kind'] in ('Var', 'ParmVar')} - {''}
            for use in nodes:
                arc = use.get('arcana', '')
                if use['kind'] == 'CXXThis':
                    payload.extend(self.payload(use, scope, site))
                elif (use['kind'] == 'DeclRef' and 'refers_to_enclosing_variable_or_capture' in arc
                      and 'non_odr_use' not in arc):
                    key = reference(use)
                    if key in local:
                        continue
                    if key in self.variables:
                        payload.extend(self.payload(use, scope, site))
                    else:
                        payload.append(('', scope, site, None, 'value'))
        elif value['kind'] == 'CXXMemberCall' and (ref := call_ref(value)) and ref.get('detail') in ('get_future', 'share'):
            if receiver := next(iter(children(ref)), None):
                if ERASURE_TYPE.match(canonical_type(receiver)):
                    payload.extend(self.payload(receiver, scope, site))
        return payload

    @staticmethod
    def evaluated(node, *, descend_lambdas=False):
        yield node
        kind = node['kind']
        if (kind in _TASK_UNEVALUATED | {'CXXRecord', 'ParmVar'} or function(node)
                or (kind == 'Lambda' and not descend_lambdas)):
            return
        for child in children(node):
            if child.get('role') in ('expression', 'statement', 'declaration'):
                yield from DomainCollector.evaluated(child, descend_lambdas=descend_lambdas)

    def slot(self, node):
        if node and node['kind'] in ('DeclRef', 'Member') and (key := reference(node)):
            return self.path, key
        return None

    def resolve_ref(self, ref, caller, site):
        if key := self.ids.get(reference(ref)):
            return key, {}
        if pos := self.c.callee_position(ref):
            info = self.symbol(pos, ref.get('detail', ''))
            if usr := info.get('usr'):
                self.c.graph.names.setdefault(usr, info['name'])
                uri = info.get('declarationRange', {}).get('uri', '')
                if uri and not uri.startswith(('file:///usr/', 'file:///lib/')) and uri not in self.pinned.values():
                    self.g.external.append((caller, site, uri))
                return usr, info
        return None, {}

    @staticmethod
    def function_ref(node):
        if node['kind'] == 'UnaryOperator' and node.get('detail') == '&':
            node = next(iter(domain_exprs(node)), node)
        return node['kind'] == 'DeclRef' and re.search(r"\bFunction 0x[0-9a-f]+ '", node.get('arcana', ''))

    def callable(self, node, caller, site):
        value = self.unwrap(node, closure=True)
        if value['kind'] == 'Lambda':
            return self.lambdas[canonical_type(value)]
        if value['kind'] == 'UnaryOperator' and value.get('detail') == '&' and domain_exprs(value):
            value = self.unwrap(domain_exprs(value)[0])
        if value['kind'] == 'DeclRef' and re.search(r"\bFunction 0x[0-9a-f]+ '", value.get('arcana', '')):
            return self.resolve_ref(value, caller, site)[0]
        return None

    def invocation_arity(self, args):
        if any(arg.get('role') != 'expression' or self.unwrap(arg)['kind'] in (
                'PackExpansion', 'Recovery', DEFAULT_ARG) for arg in args):
            return None
        return len(args)

    def lambda_defaults(self, node, target, arity, site, *, caller=None, bit=0, label='lambda'):
        if arity is None:
            self.g.gap(site, 'cannot determine callback invocation arity at ' + label)
            return
        if node['kind'] != 'Lambda':
            return
        params = (c for c in children(node) if c['kind'] == 'ParmVar')
        omitted = [i for i, p in enumerate(params) if i >= arity and _TaskFlow.init(p)]
        if omitted and caller is None:
            # Defaults run at this invocation, not in the shared lambda body.
            caller = self.context('callback defaults for ' + label, site)
            for domain in (CO, NATIVE):
                if bit & domain:
                    self.g.roots[caller][domain] = site
        self.g.default_uses.extend((caller, target, index, site) for index in omitted)

    def boundary(self, args, index, bit, label, caller, scope, site, *, arity, named=False):
        if index >= len(args):
            self.g.gap(site, 'missing callback for ' + label)
            return None
        cb = self.unwrap(args[index], closure=True)
        target = self.callable(cb, caller, site)
        if target:
            for domain in (CO, NATIVE):
                if bit & domain:
                    self.g.roots[target][domain] = site
        if not target or (not named and cb['kind'] != 'Lambda'):
            self.g.gap(site, 'callback is not a direct lambda at ' + label)
        self.lambda_defaults(cb, target, arity, site, bit=bit, label=label)
        payload = [item for arg in args[index:] for item in self.payload(arg, scope, site)]
        self.g.payloads.append((label, site, payload))
        return cb

    def bind_parts(self, node):
        op = self.unwrap(node)
        if op['kind'] == 'DeclRef' and reference(op) not in self.modified:
            op = self.unwrap(self.initializers.get(reference(op)))
        if op and op.get('range') and op['kind'] == 'Call':
            pos = op['range']['start']
            if self.c.token(pos) == 'bbt_co_bind' and self.c.trusted(pos, 'bbt_co_bind'):
                return children(op)[1:]
        return ()

    def visit(self, node, uid, scope, *, at, generated=False, entry=None):
        k = node['kind']
        if (node.get('role') in ('type', 'specifier', 'attribute')
                or k in _TASK_UNEVALUATED | {'CXXRecord', DEFAULT_ARG} | DEFAULT_INIT or function(node)):
            return
        span = node.get('range')
        site = self.c.site(node) if span else at
        token = self.c.token(span['start']) if span else ''
        parts = children(node)
        args = domain_exprs(node)
        if k == 'Lambda':
            target = self.lambdas[canonical_type(node)]
            if entry:
                self.g.roots[target][entry] = site
                self.lambda_defaults(node, target, 0, site, bit=entry)
            self.declare_defaults((c for c in parts if c['kind'] == 'ParmVar'), target, scope, site)
            for child in parts:
                if child['kind'] != 'ParmVar':
                    self.visit(child, target if child is body(node) else uid, scope, at=site)
            return
        if k == 'Do' and id(node) in self.c.graph.yield_sites:
            site = self.c.graph.yield_sites[id(node)]
            self.g.anchor(uid, 'bbtco_yield', site, site, CO, async_only=True)
            return
        if k in ('Decl', 'DeclStmt') and token in ('bbtco_wait_for', 'bbtco_defer'):
            if origin := self.c.trusted(span['start'], token):
                generated = True
                if token == 'bbtco_wait_for':
                    self.g.anchor(uid, token, origin, site, CO, async_only=True)
                else:
                    for arg in self.evaluated(node):
                        if arg['kind'] == 'Lambda':
                            self.g.edge(uid, self.lambdas[canonical_type(arg)], site)
        if k == 'Var':
            static = _TaskFlow.storage(node)
            self.variable(node, scope, '', static=static)
            ty = canonical_type(node)
            if not ty.rstrip().endswith(('*', '&')):
                self.g.operations.append((uid, node.get('detail', 'local object'), site, (ty,), scope))
        if k == 'Return' and args:
            payload = self.payload(args[0], scope, site)
            self.g.returned_values[uid].extend(payload)
            if ERASURE_TYPE.match(canonical_type(args[0])):
                self.g.payloads.append(('erased return', site, payload))
        if k in CONSTRUCT_KINDS | {'InitList', 'CXXDelete', 'CXXBindTemporary'}:
            ty = canonical_type(node)
            if k in CONSTRUCT_KINDS:
                signature = next((m[2] or m[1] for m in AST_TYPE.finditer(node.get('arcana', ''))
                                  if (m[2] or m[1]).startswith('void (')), '')
                indexes = tuple(i for i, c in enumerate(p for p in parts if p.get('role') == 'expression')
                                if c['kind'] == DEFAULT_ARG)
                self.g.constructor_uses.append((uid, ty, scope, constructor_signature(signature), site, indexes))
            if k == 'InitList':
                self.g.aggregate_uses.append((uid, ty, scope, site, tuple((c['kind'], canonical_type(c)) for c in args)))
            if args and THREAD_TYPE.fullmatch(ty):
                if not THREAD_TYPE.fullmatch(canonical_type(args[0]).removesuffix(' &&')):
                    # jthread may prepend a stop token, unlike thread.
                    arity = None if ty.endswith('jthread') else self.invocation_arity(args[1:])
                    self.boundary(args, 0, NATIVE, ty, uid, scope, site, arity=arity)
            if k == 'CXXDelete' and args:
                ty = canonical_type(args[0])
            self.g.operations.append((uid, k, site, (ty,), scope))
            if args and SMART_POINTER.match(ty):
                source = canonical_type(args[0])
                if SMART_POINTER.match(source):
                    self.g.upcasts.append(('smart-pointer conversion', site, source, ty, scope))
        if k.endswith('Cast') and 'DerivedToBase' in node.get('detail', '') and args:
            self.g.upcasts.append(('derived-to-base conversion', site, canonical_type(args[0]), canonical_type(node), scope))
        if k == 'BinaryOperator' and node.get('detail') == '=' and len(args) == 2:
            self.store(args[0], args[1], scope, site)
        if k in CALL_KINDS and (span or not generated):
            generated = self.call(node, uid, scope, site, token) or generated
        for child in parts:
            self.visit(child, uid, scope, at=site, generated=generated)

    def store(self, lhs, rhs, scope, site):
        lhs = self.unwrap(lhs)
        if slot := self.slot(lhs):
            self.modified.add(slot[1])
            self.g.stored_values[slot].extend(self.payload(rhs, scope, site))

    def default_arguments(self, caller, target, site, parts):
        args = (c for c in parts if c.get('role') == 'expression')
        for index, arg in enumerate(args):
            if arg['kind'] == DEFAULT_ARG:
                self.g.default_uses.append((caller, target, index, site))

    def call(self, node, uid, scope, site, token):
        ref, parts = call_ref(node), children(node)
        if not ref:
            self.g.indirect.append((uid, site, 'call without a resolvable target'))
            return False
        name = ref.get('detail', '')
        arc = ref.get('arcana', '')
        operand = parts[1] if node['kind'] == 'CXXOperatorCall' and len(parts) > 1 else next(iter(children(ref)), {})
        ty = canonical_type(operand)
        if token in TASK_MACROS or token.startswith('bbtco_ev_') or token in ('bbt_co_fire', 'bbt_co_bind'):
            if not self.c.trusted(node['range']['start'], token):
                self.g.gap(site, 'untrusted task boundary: ' + token)
            elif name in ('operator-', 'operator+') and ty in ('bbt::co::_CoHelper', 'bbt::co::_EventHelper'):
                arity = 2 if ty == 'bbt::co::_EventHelper' else 0
                self.boundary(parts, len(parts) - 1, CO, token, uid, scope, site, arity=arity)
                return True
            elif name == 'BindAsyncOperation' and token == 'bbt_co_bind':
                # Binding only stores the arguments. Run or fire applies omitted defaults.
                self.g.operations.append((uid, token, site, (canonical_type(node),), scope))
                return True
            elif name == 'operator->*' and token == 'bbt_co_fire':
                args = self.bind_parts(parts[-1])
                if args:
                    self.boundary(args, 0, CO, token, uid, scope, site, arity=self.invocation_arity(args[1:]))
                else:
                    self.g.gap(site, 'unresolved bound operation at fire')
                    self.g.payloads.append((token, site, self.payload(parts[-1], scope, site)))
                return True
        if token == 'bbtco_sleep':
            if origin := self.c.trusted(node['range']['start'], token):
                self.g.anchor(uid, token, origin, site, CO, async_only=True)
                return True
        if index := self.c.task_callback(node, ref):
            bit = BOTH if name == 'OnMainTaskDone' else CO
            self.boundary(parts, index, bit, name, uid, scope, site, arity=0, named=bit == BOTH)
            return False
        if name == 'operator()' and ty:
            closure_type = ty.removeprefix('const ')
            if target := self.lambdas.get(closure_type):
                self.g.edge(uid, target, site)
                self.default_arguments(uid, target, site, parts[2:])
                return False
            if ERASURE_TYPE.match(ty):
                self.g.indirect.append((uid, site, 'type-erased callable has no proven target'))
                return False
        if name in ('operator=', 'set_value', 'emplace') and len(parts) > 1 and ERASURE_TYPE.match(ty):
            self.store(operand, parts[-1], scope, site)
        if ref['kind'] == 'DeclRef' and not re.search(r"\b(?:Function|CXXMethod) 0x[0-9a-f]+ '", arc) or (
                ref['kind'] == 'Member' and "'<bound member function type>'" not in arc):
            self.g.indirect.append((uid, site, 'indirect call: ' + name))
            return False
        if name in self.c.C_STD_ALIASES and (pos := self.c.callee_position(ref)) and self.c.is_c_stdio_alias(
                name, self.c.lookup('symbolInfo', pos) or []):
            return False
        target, info = self.resolve_ref(ref, uid, site)
        location = info.get('declarationRange', {})
        uri = location.get('uri')
        owner = (info.get('containerName') or '').removesuffix('::')
        if not uri or not uri.startswith(('file:///usr/', 'file:///lib/')):
            start = 2 if node['kind'] == 'CXXOperatorCall' and ' CXXMethod ' in arc else 1
            self.default_arguments(uid, target, site, parts[start:])
        if target:
            self.g.edge(uid, target, site)
        elif ref['kind'] == 'DeclRef' and ref.get('range') and not name.startswith('operator'):
            self.g.indirect.append((uid, site, 'cannot resolve declaration for ' + name))
        if (location and name == 'pthread_create' and owner == '' and uri.startswith('file:///usr/')):
            self.boundary(parts, 3, NATIVE, name, uid, scope, site, arity=1, named=True)
        if uri == (self.c.graph.header_root / RUNTIME_MAIN).as_uri() and owner == 'bbt::co::RuntimeMain' and name.startswith('Run'):
            self.g.seed(target, NATIVE, self.header_site(RUNTIME_MAIN, location))
        if uri == (self.c.graph.header_root / SYNTAX / 'Async.hpp').as_uri() and name == 'Run' and 'AsyncOperation<' in owner:
            self.g.seed(target, CO, self.header_site(SYNTAX + 'Async.hpp', location), async_only=True)
            args = self.bind_parts(operand)
            if args and (callback := self.callable(args[0], uid, site)):
                self.g.edge(uid, callback, site)
                self.lambda_defaults(self.unwrap(args[0], closure=True), callback, self.invocation_arity(args[1:]),
                                     site, caller=uid, label='Run')
            else:
                self.g.indirect.append((uid, site, 'unresolved operation target at Run'))
        chan_header = 'bbt/coroutine/sync/Chan.hpp'
        if uri == (self.c.graph.header_root / chan_header).as_uri() and (
                name in ('Read', 'Write', 'ReadAll') or (name in ('TryRead', 'TryWrite') and len(parts) > 2)):
            self.g.seed(target, CO, self.header_site(chan_header, location), async_only=True)
        candidates = [owner, canonical_type(node)]
        if ref['kind'] == 'Member' or node['kind'] == 'CXXOperatorCall':
            candidates.append(ty)
        self.g.operations.append((uid, name, site, tuple(candidates), scope))
        return False

    @staticmethod
    def header_site(header, location):
        line, col = pos_key(location['range']['start'])
        return header, line + 1, col + 1
