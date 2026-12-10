# usage: bench.py SCENE W H FRAMES OUT.pfm -- extra cleverfx args
# Runs the render 5 times (first is warm-up); prints min and median ms/frame of the rest (the GPU is shared: min ~ uncontended cost).
import subprocess, sys, re, statistics
scene, w, h, frames, out = sys.argv[1:6]
extra = sys.argv[7:] if len(sys.argv) > 6 and sys.argv[6] == '--' else []
cmd = ['./cleverfx', 'render', scene, '--w', w, '--h', h, '--frames', frames, '--adaptive', '0',
       '--denoiser', 'none', '--no-overlay', '--grade', 'none', '--out', 'out/bench/bench.mp4',
       '--dump-linear', str(int(frames) - 1), out] + extra
times = []
for i in range(5):
    r = subprocess.run(cmd, capture_output=True, text=True)
    m = re.search(r'RENDER: [0-9.]+ s \(([0-9.]+) ms/frame', r.stderr + r.stdout)
    if not m:
        print('FAILED', ' '.join(cmd)); print(r.stderr[-2000:]); sys.exit(1)
    times.append(float(m.group(1)))
print('%-60s min %7.1f  median %7.1f ms/frame  (runs %s)' % (' '.join(extra), min(times[1:]), statistics.median(times[1:]), ', '.join('%.0f' % t for t in times)))
