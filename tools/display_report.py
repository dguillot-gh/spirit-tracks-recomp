"""What a compositor refreshing at `hz` (60) shows from a pacing log (ST_PACE_TRACE, frontend/src/main.cpp).

    python tools/display_report.py pace.txt [hz]

Each image is finished when its swap returns; at every refresh the screen shows the last image finished by then.
For each refresh phase (0 to one refresh, in 0.25 ms steps) it follows the moments of the game shown refresh after
refresh: even motion advances the moment by one refresh each time. Prints, over all phases: the share of refreshes
whose moment step is off by more than 4 ms (an image shown twice, skipped, or blended to the wrong moment), and the
RMS of (moment step - refresh).
"""
import math
import sys

FRAME = 1000 / 59.8261


def load(path):
    shown = []  # (swap return ms, moment ms)
    for line in open(path):
        p = line.split()
        if not p:
            continue
        if p[0] == 'D' and len(p) >= 3:  # 60 fps / off: one image per emulated frame
            shown.append((float(p[2]), int(p[1]) * FRAME))
        elif p[0] != 'E' and len(p) >= 8:  # Free: frame, t0, swap return, planned, shown, x, blended, swap-paced
            frame, t0, ret, planned, base, x = int(p[0]), float(p[1]), float(p[2]), float(p[3]), float(p[4]), float(p[5])
            shown.append((ret, base + min(max(x, 0.0), 0.999) * FRAME))
    return shown[120:]  # (settling)


def main(path, hz=60.0):
    shown = load(path)
    period = 1000 / hz
    if len(shown) < 10:
        print('too few images')
        return
    t_first, t_last = shown[0][0], shown[-1][0]
    bad_total = refreshes_total = 0
    sq = 0.0
    phases = [k * 0.25 for k in range(int(period / 0.25))]
    worst = 0.0
    for phase in phases:
        k = 0
        prev = None
        bad = n = 0
        r = t_first + phase
        while r < t_last:
            while k + 1 < len(shown) and shown[k + 1][0] <= r:
                k += 1
            m = shown[k][1]
            if prev is not None:
                step = m - prev
                n += 1
                sq += (step - period) ** 2
                bad += abs(step - period) > 4
            prev = m
            r += period
        bad_total += bad
        refreshes_total += n
        worst = max(worst, bad / max(n, 1))
    print(f'{len(shown)} images over {(t_last - t_first) / 1000:.1f} s ({len(shown) / (t_last - t_first) * 1000:.1f} a second)')
    print(f'refreshes with an uneven step (>4 ms off): {100 * bad_total / refreshes_total:.1f}% on average over the '
          f'phases, {100 * worst:.1f}% at the worst phase; RMS step error {math.sqrt(sq / refreshes_total):.2f} ms')


if __name__ == '__main__':
    main(sys.argv[1], float(sys.argv[2]) if len(sys.argv) > 2 else 60.0)
