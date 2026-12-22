"""Render Callgrind Ir with --separate-callers=30 (not sampled time)."""
import collections
import html
import pathlib
import sys


def read(path):
    names = {}
    costs = collections.Counter()
    edge = False
    with path.open() as lines:
        for line in lines:
            if line.startswith('events:') and line.split()[1:] != ['Ir']:
                raise ValueError('expected only Ir')
            if line.startswith(('fn=', 'cfn=')):
                key, _, name = line.rstrip().split('=', 1)[1].partition(' ')
                if name:
                    names[key] = name
                if line.startswith('fn='):
                    current = key
            elif line.startswith('calls='):
                edge = True
            elif line[0] in '+-*0123456789':
                if not edge:  # Only self cost; call edges repeat the callee cost.
                    costs[current] += int(line.split()[1])
                edge = False
            elif line.startswith('totals:'):
                total = int(line.split()[1])
    if sum(costs.values()) != total:
        raise ValueError(f'{path}: self costs do not sum to Ir')
    stacks = collections.Counter()
    for key, cost in costs.items():
        stacks[tuple(reversed(names[key].split("'")))] += cost
    return stacks, total


def render(path):
    stacks, total = read(path)
    frames = collections.Counter()
    leaves = collections.Counter()
    for stack, cost in stacks.items():
        leaves[stack[-1]] += cost
        for i in range(1, len(stack) + 1):
            frames[stack[:i]] += cost
    height = max(map(len, stacks)) * 18 + 50
    with path.with_suffix(path.suffix + '.svg').open('w') as out:
        print(f'<svg xmlns="http://www.w3.org/2000/svg" width="1500" height="{height}" '
              'font-family="monospace" font-size="12">', file=out)
        print(f'<text x="8" y="18">{html.escape(path.name)} | {total:,} user instructions | '
              'bottom: callers; hover for details</text>', file=out)
        cursor = collections.Counter()
        for stack, cost in sorted(frames.items()):
            x = cursor[stack[:-1]]
            w = 1500 * cost / total
            cursor[stack] = x
            cursor[stack[:-1]] += w
            if w < 0.4:
                continue
            y = height - 18 * len(stack)
            name = html.escape(stack[-1])
            label = html.escape(stack[-1][:max(0, int((w - 6) / 7.5))])
            print(f'<g><title>{name}: {cost:,} ({cost/total:.2%})</title>'
                  f'<rect x="{x:.2f}" y="{y}" width="{w:.2f}" height="17" '
                  f'fill="rgb(255,{100 + sum(map(ord, stack[-1])) % 120},70)"/>'
                  f'<text x="{x+2:.2f}" y="{y+13}">{label}</text></g>', file=out)
        print('</svg>', file=out)
    print(path.name, total, 'Ir')
    for name, cost in leaves.most_common(8):
        print(f'  {cost/total:6.2%} self {name}')
    for stack, cost in stacks.most_common(3):
        print(f'  {cost/total:6.2%} stack', ' / '.join(stack))


for arg in sys.argv[1:]:
    render(pathlib.Path(arg))
