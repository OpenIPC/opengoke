#!/usr/bin/env python3
"""Compare our hw_crypto.ko's register accesses with the SDK's.

  test_hw_crypto.py SDK-hw_crypto.ko OUR-hw_crypto.ko
"""
import random
import sys
from kosim import Module


def run(path, seed):
    rng, dev = random.Random(seed), random.Random(seed + 1)
    imports = {'gk_cry_readl': lambda m, a: dev.choice((0, dev.getrandbits(32))),
               'gk_cry_writel': lambda m, a, v: 0}
    m = Module(path, imports)
    ctx, out = m.alloc(84), []
    for _ in range(400):
        m.w32(ctx, rng.randint(0, 4))
        m.w(ctx + 4, rng.randbytes(80))
        m.log.clear()
        if rng.random() < .3: ret = m.call('gk_crypto_loadkey', ctx, rng.randint(0, 3)) and None
        else: ret = m.call('gk_crypto_ProcessData', ctx, rng.randint(0, 2))
        out.append((ret, list(m.log), m.r(ctx, 84)))
    return out


if __name__ == '__main__':
    n = 0
    for seed in range(5):
        for i, (a, b) in enumerate(zip(run(sys.argv[1], seed), run(sys.argv[2], seed))):
            if a != b: sys.exit('seed %d, call %d differs\n SDK  %r\n ours %r' % (seed, i, a, b))
            n += 1
    print('same in %d calls' % n)
