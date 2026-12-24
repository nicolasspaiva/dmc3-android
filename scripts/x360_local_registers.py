#!/usr/bin/env python3
"""Transforma registradores não voláteis (r14-r31, f14-f31, v14-v31, v64-v127) em variáveis locais no código
gerado pelo XenonRecomp (recomp/ppc), função por função.

O XenonRecomp tem a opção non_volatile_as_local, mas ela supõe que toda função segue a convenção de chamada, e
no DMC3 mais de 200 não seguem (funclets de SEH, epílogos divididos, rotinas em assembly). Aqui o programa
inteiro é analisado antes. Para cada função:
  - dep:  registradores cujo valor de entrada ela usa (fora o salvar no prólogo), direta ou indiretamente;
  - leak: registradores que ela pode devolver diferentes de como recebeu.
Um registrador só vira local numa função se não estiver no dep nem no leak dela e das que ela chama. Os
salvamentos e restaurações que deixam de ter efeito saem do código.

Uso: python scripts/x360_local_registers.py [pasta]      (padrão: recomp/ppc; rodar depois do XenonRecomp)
Arquivos já convertidos são reconhecidos pela primeira linha; se houver algum, nada é alterado.
"""
import glob, os, re, sys, time
from collections import defaultdict
from multiprocessing import Pool

MARK = '// registradores não voláteis locais (scripts/x360_local_registers.py)\n'

# bit de cada registrador nas máscaras
REGS = [f'r{i}' for i in range(14, 32)] + [f'f{i}' for i in range(14, 32)] + \
       [f'v{i}' for i in range(14, 32)] + [f'v{i}' for i in range(64, 128)]
BIT = {name: 1 << i for i, name in enumerate(REGS)}
ALL = (1 << len(REGS)) - 1

REG = re.compile(r'\bctx\.([rfv]\d+)\b')
FULL_WRITE = re.compile(r'\t+ctx\.([rfv]\d+)(?:\.[usf]64)? = ')
VECTOR_WRITE = re.compile(r'\t+simde_mm_store_(?:si128|ps|pd)\((?:\(simde__m128i\*\))?ctx\.(v\d+)\.\w+, ')
ELEMENT_WRITE = re.compile(r'\t+ctx\.(v\d+)\.([usf])(8|16|32|64)\[(\d+)\] = ')
ANY_WRITE = re.compile(r'\bctx\.([rfv]\d+)(?:\.\w+)?(?:\[\d+\])? [-+|&^]?= ')
GOTO = re.compile(r'goto (loc_[0-9A-F]+);')
CALL = re.compile(r'\t+(\w+)\(ctx, base\);')
HELPER = re.compile(r'__(save|rest)(gprlr|fpr|vmx)_(\d+)$')
SAVE = re.compile(r'\t// (?:std|stfd) ([rf]\d+),(-\d+)\(r1\)$')
RESTORE = re.compile(r'\t// (?:ld|lfd) ([rf]\d+),(-\d+)\(r1\)$')
VSAVE = re.compile(r'\t// stvx(?:128)? (v\d+),r1,(r\d+)$')
VRESTORE = re.compile(r'\t// lvx(?:128)? (v\d+),r1,(r\d+)$')
DIVIDE = re.compile(r'\t// divwu?\.? (r\d+),')     # a metade alta do resultado é indefinida no PowerPC
SEH_DATA = '\t// lwz r19,20356(r16)\n'            # 0x82704F84, o endereço de __C_specific_handler antes da próxima função
LI = re.compile(r'\t// li (r\d+),(-?\d+)$')
HEADER = re.compile(r'PPC_FUNC_IMPL\((?:__imp__)?(\w+)\) \{$')


def helper_mask(kind, first):
    letter = {'gprlr': 'r', 'fpr': 'f', 'vmx': 'v'}[kind]
    last = 128 if first >= 64 else 32
    return sum(BIT[f'{letter}{i}'] for i in range(first, last))


def mask_of(names):
    m = 0
    for n in names:
        m |= BIT.get(n, 0)
    return m


def names_of(mask):
    return [r for r in REGS if mask & BIT[r]]


class Parsed:
    """Eventos de uma função, em blocos. Evento: (tipo, máscara, extra, número da instrução)."""
    __slots__ = ('blocks', 'labels', 'setjmp', 'calls')


def parse(lines):
    """lines: corpo da função. Devolve Parsed."""
    p = Parsed()
    blocks, labels = [[]], {}
    p.setjmp = False
    p.calls = set()
    constants = {}
    group = -1                     # índice da linha do comentário da instrução
    pending = None                 # salvamento/restauração reconhecido pelo comentário: (tipo, bit, deslocamento)
    elements = {}                  # escritas por elemento da instrução atual
    in_switch = False
    divided = None                 # destino do divw atual
    current = blocks[0]

    def flush_elements():
        for name, (bits, size) in elements.items():
            if bits == (1 << (128 // size)) - 1:
                current.append(('W', BIT[name], None, group))
            else:
                current.append(('R', BIT[name], None, group))
                current.append(('P', BIT[name], None, group))
        elements.clear()

    for i, line in enumerate(lines):
        if line.startswith('\t// '):
            if elements:
                flush_elements()
            if line == SEH_DATA:
                current.append(('E', 0, None, group))
                current = []
                blocks.append(current)
            group, pending = i, None
            text = line.rstrip('\n')
            divided = m[1] if (m := DIVIDE.match(text)) else None
            if m := SAVE.match(text):
                pending = ('S', BIT.get(m[1], 0), int(m[2]))
            elif m := RESTORE.match(text):
                pending = ('L', BIT.get(m[1], 0), int(m[2]))
            elif m := LI.match(text):
                constants[m[1]] = int(m[2])
            elif (m := VSAVE.match(text)) and m[2] in constants:
                pending = ('S', BIT.get(m[1], 0), constants[m[2]])
            elif (m := VRESTORE.match(text)) and m[2] in constants:
                pending = ('L', BIT.get(m[1], 0), constants[m[2]])
            if pending and not pending[1]:
                pending = None
            continue
        if line.startswith('loc_'):
            if elements:
                flush_elements()
            label = line.rstrip(':\n')
            index = len(blocks)
            current.append(('J', 0, index, group))
            current = []
            blocks.append(current)
            labels[label] = index
            constants.clear()
            continue

        stripped = line.strip()
        if 'ctx.' in line:
            if pending and pending[1] & mask_of(REG.findall(line)):   # o endereço usa r1, que não é analisado
                current.append((pending[0], pending[1], pending[2], group))
                pending = None
            elif m := (FULL_WRITE.match(line) or VECTOR_WRITE.match(line) or
                       (divided and line.startswith(f'\tctx.{divided}.') and ANY_WRITE.match(line, 1))):
                reads = mask_of(REG.findall(line, m.end()))
                if reads:
                    current.append(('R', reads, None, group))
                if m[1] in BIT:
                    current.append(('W', BIT[m[1]], None, group))
            elif m := ELEMENT_WRITE.match(line):
                reads = mask_of(REG.findall(line, m.end()))
                if reads:
                    current.append(('R', reads, None, group))
                if m[1] in BIT:
                    size, index = int(m[3]), int(m[4])
                    bits, old = elements.get(m[1], (0, size))
                    if old != size:
                        bits = 0
                    elements[m[1]] = (bits | 1 << index, size)
            else:
                reads = mask_of(REG.findall(line))
                if reads:
                    current.append(('R', reads, None, group))
                    if writes := mask_of(ANY_WRITE.findall(line)):
                        current.append(('P', writes, None, group))

        # controle de fluxo
        if 'setjmp(' in line:
            p.setjmp = True
        if in_switch:
            if m := GOTO.search(line):
                current.append(('G', 0, m[1], group))
            elif stripped == '}':
                in_switch = False
                current.append(('E', 0, None, group))
                current = []
                blocks.append(current)
        elif stripped.startswith('switch ('):
            in_switch = True
        elif stripped.startswith('if ('):
            if elements:
                flush_elements()
            if m := GOTO.search(line):
                current.append(('G', 0, m[1], group))
            elif stripped.endswith('return;'):
                current.append(('X', 0, None, group))
            elif stripped.endswith('{'):
                current.append(('{', 0, None, group))
            elif 'return' in stripped or not stripped.endswith(';'):
                raise RuntimeError(f'if desconhecido: {line!r}')
        elif stripped == '}':
            if line.startswith('\t'):
                current.append(('}', 0, None, group))
        elif stripped.startswith('goto '):
            current.append(('G', 0, GOTO.search(line)[1], group))
            current.append(('E', 0, None, group))
            current = []
            blocks.append(current)
        elif stripped == 'return;':
            if line.startswith('\t\t'):            # dentro de "if (...) {"
                current.append(('X', 0, None, group))
            else:
                current.append(('X', 0, None, group))
                current.append(('E', 0, None, group))
                current = []
                blocks.append(current)
        elif stripped.startswith('longjmp('):
            pass
        elif stripped.startswith('PPC_CALL_INDIRECT_FUNC('):
            current.append(('I', 0, None, group))
        elif m := CALL.match(line):
            if h := HELPER.match(m[1]):
                current.append(('S' if h[1] == 'save' else 'L', helper_mask(h[2], int(h[3])), 'h', group))
            else:
                p.calls.add(m[1])
                current.append(('C', 0, m[1], group))
    if elements:
        flush_elements()
    current.append(('X', 0, None, group))          # cai no fim da função
    p.blocks, p.labels = blocks, labels
    return p


class Summary:
    __slots__ = ('dep', 'leak', 'calls', 'used', 'saves', 'helpers')


HELPER_SAVED = len(REGS)            # em "saved", os bits altos são os salvamentos de __savegprlr/fpr/vmx


def analyse(p, leaks):
    """dep local, leak, máscara "pode ainda ter o valor de entrada" em cada chamada e salvamentos reconhecidos.

    Só conta como salvamento o que está no bloco de entrada e guarda o registrador ainda intacto; guardar em outro
    ponto é uma leitura comum. Restaurar de um lugar que não foi salvo é uma escrita comum: é assim que os
    epílogos separados da função original aparecem como "leak".
    """
    blocks, labels = p.blocks, p.labels
    n = len(blocks)
    # estado de entrada de cada bloco: (pode ser o de entrada, é com certeza o de entrada, com certeza salvo)
    states = [None] * n
    states[0] = (ALL, ALL, 0)
    offsets = {}
    work = [0]

    def join(target, state):
        old = states[target]
        new = state if old is None else (old[0] | state[0], old[1] & state[1], old[2] & state[2])
        if new != old:
            states[target] = new
            work.append(target)

    def run(index, visit=None):
        may, must, saved = states[index]
        stack = []
        for event in blocks[index]:
            kind, mask, extra, _ = event
            done = 0                      # o que um salvamento ou uma restauração reconhecida abrange
            if kind == 'W':
                may &= ~mask
                must &= ~mask
            elif kind == 'P':
                must &= ~mask
            elif kind == 'S':
                if index == 0:
                    if extra == 'h':
                        done = mask & must
                        saved |= done << HELPER_SAVED
                    elif mask & must and offsets.setdefault(mask, extra) == extra:
                        done = mask
                        saved |= mask
            elif kind == 'L':
                if extra == 'h':
                    done = mask & saved >> HELPER_SAVED
                elif offsets.get(mask) == extra:
                    done = mask & saved
            if visit:
                visit(event, may, done)
            if kind == 'L':
                may = may & ~mask | done
                must = must & ~mask | done
            elif kind == 'X':
                if visit:
                    s.leak |= ALL & ~must
            elif kind == 'C':
                must &= ~leaks.get(extra, 0)
            elif kind == 'G':
                if visit is None:
                    join(labels[extra], (may, must, saved))
            elif kind == 'J':
                if visit is None:
                    join(extra, (may, must, saved))
            elif kind == '{':
                stack.append((may, must, saved))
            elif kind == '}':
                may, must, saved = stack.pop()

    while work:
        run(work.pop())

    s = Summary()
    s.dep = s.leak = s.used = s.helpers = 0
    s.saves = {}                    # instrução -> (máscara, tipo), para retirar do código
    calls = defaultdict(int)

    def visit(event, may, done):
        kind, mask, extra, group = event
        if kind == 'R':
            s.used |= mask
            s.dep |= mask & may
        elif kind in 'WP':
            s.used |= mask
        elif kind in 'SL':
            if extra == 'h':
                s.helpers |= mask
            if done == mask:
                s.saves[group] = (mask, extra)
            else:
                rest = mask & ~done
                s.used |= rest
                if kind == 'S':
                    s.dep |= rest & may
                if extra == 'h':
                    # __savegprlr mexe no contexto: o que ele lê ou grava fora do par precisa continuar lá
                    s.dep |= rest
        elif kind == 'C':
            calls[extra] |= may

    for index in range(n):
        if states[index] is not None:
            run(index, visit)
    if p.setjmp:                    # setjmp e longjmp salvam e devolvem o contexto inteiro
        s.dep |= s.used
    s.calls = dict(calls)
    return s


def functions_of(lines):
    """(nome, primeira linha do corpo, linha do '}' final) de cada função do arquivo"""
    name = None
    for i, line in enumerate(lines):
        if name is None:
            if line.startswith('PPC_FUNC_IMPL('):
                name, start = HEADER.match(line)[1], i + 1
        elif line == '}\n':
            yield name, start, i
            name = None


def summarize_file(path):
    lines = open(path, encoding='utf-8').readlines()
    if lines and lines[0] == MARK:
        return None
    result = {}
    for name, start, end in functions_of(lines):
        if HELPER.match(name):
            continue
        body = lines[start:end]
        parsed = parse(body)
        result[name] = (analyse(parsed, {}), parsed if parsed.calls else None)
    return result


def rewrite_file(job):
    path, plans = job
    lines = open(path, encoding='utf-8').readlines()
    out, position = [MARK], 0
    dropped = 0
    for name, start, end in functions_of(lines):
        plan = plans.get(name)
        if not plan:
            continue
        local, drop, saves = plan          # máscaras e {instrução: (máscara, tipo)}
        out += lines[position:start + 1]   # inclui PPC_FUNC_PROLOGUE();
        position = start + 1
        names = set(names_of(local))
        out += [f'\t{"PPCVRegister" if r[0] == "v" else "PPCRegister"} {r}{{}};\n' for r in REGS if r in names]
        replace = lambda m: m[1] if m[1] in names else m[0]
        i = start + 1
        while i < end:
            line = lines[i]
            saved = saves.get(i - start)
            if saved and saved[0] & ~drop == 0:
                out.append(line)
                i += 1
                while i < end and not lines[i].startswith('\t// ') and not lines[i].startswith('loc_'):
                    text = lines[i]
                    i += 1
                    if saved[1] == 'h':
                        call = CALL.match(text)
                        if not call:       # ctx.lr = ...; e o return do salto final
                            if not text.startswith('\tctx.lr'):
                                out.append(text)
                        elif call[1].startswith('__savegprlr'):
                            # o endereço de retorno continua na pilha, para o rastro de chamadas
                            out.append('\tPPC_STORE_U32(ctx.r1.u32 + -8, ctx.r12.u32);\n')
                        dropped += bool(call)
                    elif saved[0] & mask_of(REG.findall(text)):
                        dropped += 1
                    else:                  # troca do modo de arredondamento
                        out.append(text)
                continue
            out.append(REG.sub(replace, line) if names and 'ctx.' in line and not line.startswith('\t// ') else line)
            i += 1
        position = end
    out += lines[position:]
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.writelines(out)
    return dropped


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    check = '--analise' in sys.argv        # só mostra o resultado
    root = args[0] if args else os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'recomp', 'ppc')
    paths = glob.glob(os.path.join(root, 'ppc_recomp.*.cpp'))
    if not paths:
        raise SystemExit(f'nenhum ppc_recomp.*.cpp em {root}')
    began = time.time()
    with Pool() as pool:
        files = pool.map(summarize_file, paths, 1)
        if any(f is None for f in files):
            raise SystemExit('já convertido; rode o XenonRecomp de novo antes')
        summary, parsed = {}, {}
        for f in files:
            for name, (s, p) in f.items():
                summary[name] = s
                if p:
                    parsed[name] = p
        callers = defaultdict(set)
        for name, p in parsed.items():
            for c in p.calls:
                callers[c].add(name)

        # leak: refaz a análise de quem chama uma função que não preserva os registradores
        leaks = {n: s.leak for n, s in summary.items() if s.leak}
        work = set().union(*(callers[n] for n in leaks)) if leaks else set()
        while work:
            name = work.pop()
            s = analyse(parsed[name], leaks)
            summary[name] = s
            if s.leak != leaks.get(name, 0):
                leaks[name] = s.leak | leaks.get(name, 0)
                work |= callers[name]
        # dep: o que a chamada lê e que ainda pode ser o valor de entrada da chamadora
        deps = {n: s.dep for n, s in summary.items()}
        work = {n for n, d in deps.items() if d}
        while work:
            name = work.pop()
            for caller in callers[name]:
                add = deps[name] & summary[caller].calls.get(name, 0) & ~deps[caller]
                if add:
                    deps[caller] |= add
                    work.add(caller)

        keep = {}
        for name, s in summary.items():
            k = deps[name] | leaks.get(name, 0)
            for c in s.calls:
                k |= deps.get(c, 0) | leaks.get(c, 0)
            keep[name] = k

        used = converted = full = 0
        plans = []
        for path, f in zip(paths, files):
            plan = {}
            for name in f:
                s, k = summary[name], keep[name]
                local = s.used & ~k
                drop = ALL & ~k
                if s.helpers & k:          # __savegprlr_N salva um conjunto: sai inteiro ou fica inteiro
                    drop &= ~s.helpers
                used += bin(s.used).count('1')
                converted += bin(local).count('1')
                full += bool(s.used) and local == s.used
                if local or any(m & ~drop == 0 for m, _ in s.saves.values()):
                    plan[name] = (local, drop, s.saves)
            plans.append((path, plan))
        with_used = sum(bool(s.used) for s in summary.values())
        print(f'{len(summary)} funções; {with_used} usam registradores não voláteis, {full} ficam só com locais')
        print(f'{converted} de {used} registradores viram locais; '
              f'{sum(bool(d) for d in deps.values())} funções dependem da chamadora, {len(leaks)} não preservam')
        if check:
            for name in sorted(set(leaks) | {n for n, d in deps.items() if d}):
                print(name, 'dep', ','.join(names_of(deps[name])) or '-', 'leak', ','.join(names_of(leaks.get(name, 0))) or '-',
                      'chamadoras', len(callers[name]))
            return
        dropped = sum(pool.map(rewrite_file, plans, 1))
    print(f'{dropped} salvamentos e restaurações retirados, {time.time() - began:.0f} s')


if __name__ == '__main__':
    main()
