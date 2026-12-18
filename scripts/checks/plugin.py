"""MaySuspend rules for the native-return coroutine API. Never start a parser here."""
from collections import defaultdict, deque
from dataclasses import dataclass, replace
from itertools import chain
from pathlib import Path
import re

from design import Check
from design_ast import address, body, call_ref, children, function, reference, source_range, types, walk

API = 1
VERSION = '1.0'
CONTRACT = 'bbt.may_suspend.v1'
SYNTAX = 'bbt/coroutine/syntax/'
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
}
ERRORS = {'A01', 'A02', 'A04', 'A05'}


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
    if rule == ('A07' if 'A07' in ctx.checks else min(ctx.checks)):
        for detail in sorted(graph.gaps):
            result.gap('A07', detail)
    for (file, line, column), symbol, path in graph.rows[rule]:
        msg = RULES[rule][2 if ctx.lang == 'zh' else 1]
        facts = dict(column=column, path=[dict(symbol=s, file=p, line=n, column=c) for s, (p, n, c) in path])
        result.add(file, line, symbol, f'{symbol}: {msg}', facts, contract=CONTRACT + '/' + rule,
                   status='violation' if rule in ERRORS else 'candidate')


CHECKS = [Check(key, value[0], 'contract' if key in ERRORS else 'clue', run, missing_codes=('A07',),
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


class Graph:
    def __init__(self, ctx):
        self.ctx = ctx
        self.reachable = {(ctx.root / path).as_uri() for path in ctx.sources}
        self.decls = defaultdict(list)
        self.calls = []
        self.entries = set()
        self.task_events = {}
        self.thread_local_ids = defaultdict(set)
        self.storage = {}
        self.external_vars = defaultdict(dict)
        self.yield_sites = {}
        self.blocks = []
        self.suspensions = {}
        self.uncertain = set()
        self.names = {}
        self.gaps = set()
        self.rows = defaultdict(list)
        self.seen = set()
        self.forward = {}
        self.wrapped = []
        self.finished = False
        self.collect_stack_domains = getattr(ctx, 'exports_requested', False)
        self.stack_sites = defaultdict(set)
        self.stack_entries = set()
        self.new_stack_calls = set()
        self.native_entries = set()

    def gap(self, site, reason, caller=None):
        if caller:
            self.uncertain.add(caller)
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
        self.finished = True

    def resolve_wrappers(self):
        for call, key in self.wrapped:
            chain = []
            while key and key[0] not in chain:
                name, uri, line, col = key
                chain.append(name)
                if name == 'bbt_co_await' and uri == (self.ctx.root / SYNTAX / 'Async.hpp').as_uri():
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

INCLUDE = re.compile(r'^\s*#\s*include\s*"([^"\n]+)"', re.M)


def prepare(ctx):
    """Only propose local headers; clangd must confirm each include before use."""
    graph = ctx.state['graph'] = Graph(ctx)
    todo = list(ctx.sources.items())
    while todo:
        path, text = todo.pop()
        for include in INCLUDE.findall(text):
            if Path(include).is_absolute() or '..' in Path(include).parts:
                graph.gap((path, 1, 1), 'expected a project-local header: ' + include)
                continue
            header = ctx.root / Path(path).parent / include
            if header.suffix not in {'.h', '.hh', '.hpp', '.hxx'} or not header.is_file():
                continue
            if header.resolve() != header:
                graph.gap((path, 1, 1), 'non-canonical header path: ' + include)
                continue
            relative = header.relative_to(ctx.root).as_posix()
            if relative.startswith('bbt/coroutine/') or relative in ctx.declarations:
                continue
            if len(ctx.declarations) >= 64:
                raise ValueError('more than 64 local headers; narrow the selection')
            ctx.declarations.add(relative)
            todo.append((relative, header.read_text(encoding='utf-8')))


def inspect(ctx, path, tree, lookup):
    graph = ctx.state['graph']
    if path in ctx.declarations and (ctx.root / path).as_uri() not in graph.reachable:
        graph.gap((path, 1, 1), 'unconfirmed include path')
        return
    graph.reachable.update(link.get('target') for link in lookup('documentLink', ZERO) or [])
    Collector(graph, path, lookup).collect(tree)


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
    reachable = graph.entries | graph.stack_entries | {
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
CALLABLE_WRAPPERS = {'ImplicitCast', 'MaterializeTemporary', 'CXXBindTemporary', 'CXXConstruct',
                     'CXXFunctionalCast', 'ExprWithCleanups', 'Paren', 'UnaryOperator'}


class Collector:
    def __init__(self, graph, path, lookup):
        self.graph = graph
        self.root = graph.ctx.root
        self.path = path
        self.text = graph.ctx.sources[path]
        self.clean = COMMENT.sub(lambda m: re.sub(r'[^\n]', ' ', m[0]), self.text)
        self.lookup = lookup
        self.ids = {}
        self.marked_spans = {}

    def collect(self, tree):
        for m in (*FORWARD.finditer(self.clean), *ALIAS.finditer(self.clean)):
            target = (m[4] if m.re is FORWARD else None) or 'bbt_co_await'
            ref = self.definition(self.position(m.start(2 if m.re is ALIAS else 3)), target)
            if ref:
                key = ((self.root / self.path).as_uri(), *pos_key(self.position(m.start(1))))
                self.graph.forward[key] = (target, ref['uri'], *pos_key(ref['range']['start']))
        names = list(symbols(self.lookup('documentSymbol', ZERO) or []))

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
        header = 'Async.hpp' if name.startswith('bbt_co_') else 'SyntaxMacro.hpp'
        if name.startswith('BBTCO_MAIN'):
            header = 'RuntimeMacros.hpp'
        ref = self.definition(pos, name)
        if ref and ref['uri'] == (self.root / SYNTAX / header).as_uri():
            line, col = pos_key(ref['range']['start'])
            return SYNTAX + header, line + 1, col + 1
        return None

    def token(self, pos):
        suffix = self.clean[len(self.prefix(pos)):]
        match = re.match(r'\w+', suffix)
        return match[0] if match else ''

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
                        g.entries.add(self.ids[reference(ref)])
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

    def visit(self, node, caller, entry=False):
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
        if kind in ('Do', 'DeclStmt') and 'range' in node:
            start = node['range']['start']
            macro = self.token(start)
            if macro in ('bbtco_yield', 'bbtco_wait_for') and (origin := self.trusted(start, macro)):
                self.anchor(macro, origin, caller, self.site(node), True)
                if macro == 'bbtco_yield':
                    return
        if kind in ('Call', 'CXXMemberCall', 'CXXOperatorCall'):
            entry = self.call(node, caller)
        for child in children(node):
            self.visit(child, caller, entry and child is children(node)[-1])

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
        if len(locations) == 1 and locations[0]['uri'] == (self.root / header).as_uri():
            line, col = pos_key(locations[0]['range']['start'])
            return header, line + 1, col + 1
        return None

    def stack_callback(self, arg):
        """Unwrap a directly supplied callable, never chase an alias or a factory."""
        while arg['kind'] in CALLABLE_WRAPPERS:
            parts = [c for c in children(arg) if c.get('role') == 'expression']
            if len(parts) != 1:
                return
            arg = parts[0]
        if 'range' not in arg:
            return
        if arg['kind'] == 'Lambda':
            self.graph.stack_entries.add('lambda:' + ':'.join(map(str, self.site(arg))))
        elif arg['kind'] == 'DeclRef' and ' Function ' in arg.get('arcana', ''):
            end = arg['range']['end']
            infos = self.lookup('symbolInfo', dict(end, character=end['character'] - 1)) or []
            if len(infos) == 1 and infos[0].get('usr'):
                self.graph.stack_entries.add(infos[0]['usr'])

    def stack_boundary(self, name, usr, pos, caller, site, node):
        if name not in NEW_STACK:
            return
        owner, header, indexes = NEW_STACK[name]
        prefix = f'c:@N@bbt@N@coroutine@N@detail@S@{owner}@F@{name}#'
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
            self.graph.gap(site, 'call without direct target/range', caller)
            return False
        start, name = node['range']['start'], ref.get('detail', '')
        token = self.token(start)
        if name in ('operator-', 'operator+') and token in ('bbtco', 'bbtco_ref', 'bbtco_desc', 'bbtco_noexcept'):
            if self.trusted(start, token):
                if self.graph.collect_stack_domains:
                    self.stack_callback(children(node)[-1])
                if not any(c['kind'] == 'Lambda' for c in walk(children(node)[-1])):
                    self.graph.gap(site, 'unsupported entry', caller)
                self.graph.task_events[id(node)] = 'entry'
                return True
        if name == 'BindAsyncOperation' and self.trusted(start, 'bbt_co_bind'):
            self.graph.task_events[id(node)] = 'bind'
            return False
        if name == 'operator->*' and self.trusted(start, 'bbt_co_fire'):
            self.graph.task_events[id(node)] = 'fire'
            return False
        if name == 'Create' and self.trusted(start, 'bbtco_make_comutex'):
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
        if name == 'operator=' and any(t.startswith('bbt::coroutine::detail::AsyncOperation<') for t in types(receiver)):
            return False
        # Locate a spelled identifier, including qualified calls with explicit template arguments.
        spelled = source_range(self.text, ref['range'])
        callee = re.search(r'\b' + re.escape(name) + r'(?:\s*<[^<>]*>)?$', spelled)
        if not callee:
            self.graph.gap(site, 'callee not spelled directly', caller)
            return False
        pos = self.position(len(self.prefix(ref['range']['start'])) + callee.start())
        infos = self.lookup('symbolInfo', pos) or []
        if name == 'printf' and {i.get('usr') for i in infos} == {'c:@N@std@UD@printf', 'c:@F@printf'}:
            return False
        if len(infos) != 1 or 'ParmVar ' in ref['arcana']:
            self.graph.gap(site, 'indirect or ambiguous call: ' + name, caller)
            return False
        usr = infos[0]['usr']
        if usr.startswith('c:@N@std@'):
            if name in ('move', 'forward', 'ref', 'cref') or (name == 'make_unique' and 'std::unique_ptr<int>' in types(node)):
                return False
            if name in ('lock', 'unlock') and '@unique_lock@' in usr:
                return False
        if name == 'Chan' and usr.startswith('c:@N@bbt@N@coroutine@FT@'):
            if self.origin(pos, 'bbt/coroutine/coroutine.hpp'):
                return False
        if '@F@' not in usr:
            self.graph.gap(site, 'indirect or unsupported callee: ' + name, caller)
            return False
        if self.graph.collect_stack_domains:
            self.stack_boundary(name, usr, pos, caller, site, node)
        marked = self.marker(node, caller, site)
        if usr.startswith('c:@N@bbt@N@coroutine@N@sync@') and '@Chan@F@' in usr:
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


_TASK_OP_TYPE = re.compile(r'(?:const )?bbt::coroutine::detail::AsyncOperation<.*>')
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
            operand = self.unwrap(parts[-1], construct=True) if len(parts) >= 2 else None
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
