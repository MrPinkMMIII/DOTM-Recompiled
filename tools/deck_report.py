"""Pair deck_power.py readings with local-time TF3 FPS intervals."""
import argparse
import csv
import math
import re
from datetime import datetime
from pathlib import Path


def seconds(text):
    # Game timestamps have no UTC offset. Compare wall clocks on the same Deck.
    dt = datetime.fromisoformat(text).replace(tzinfo=None)
    return (dt - datetime(1970, 1, 1)).total_seconds()


def summarize(battery, game, start=60, end=math.inf):
    with Path(battery).open(encoding='utf-8-sig', newline='') as stream:
        samples = list(csv.DictReader(stream))
    with Path(game).open(encoding='utf-8', errors='replace') as stream:
        matches = (re.search(r'^\[([\d .:-]+)\].*?TF3 FPS: ([\d.]+)', line) for line in stream)
        frames = [(seconds(m[1]), float(m[2])) for m in matches if m]
    duration = energy = count = fps_ok = both_ok = 0
    j = 1
    for a, b in zip(samples, samples[1:]):
        if any(s['battery_status'] != 'Discharging' or not s['battery_w'] for s in (a, b)):
            continue
        x, y = seconds(a['local_time']), seconds(b['local_time'])
        t, u = float(a['elapsed_s']), float(b['elapsed_s'])
        if not (0 < u-t <= 8 and 0 < y-x <= 8 and abs((y-x)-(u-t)) <= 1.1):
            continue
        wa, wb = float(a['battery_w']), float(b['battery_w'])
        if not all(math.isfinite(v) and v > 0 for v in (wa, wb)):
            continue
        low = x + max(0, (start-t)/(u-t))*(y-x)
        high = x + min(1, (end-t)/(u-t))*(y-x)
        while j < len(frames) and frames[j][0] <= low:
            j += 1
        k = j
        while k < len(frames) and frames[k-1][0] < high:
            prev = frames[k-1][0]
            now, fps = frames[k]
            k += 1
            left, right = max(low, prev), min(high, now)
            if right <= left or now-prev > 4:
                continue
            dt = right-left
            watts = wa + (wb-wa)*((left+right)/2-x)/(y-x)
            duration += dt
            energy += dt*watts
            count += dt*fps
            if fps >= 59.5:
                fps_ok += dt
                if watts <= 16:
                    both_ok += dt
    if not duration:
        raise ValueError('Нет общих интервалов. Проверьте даты, время, разряд батареи и границы замера.')
    return dict(seconds=duration, avg_fps=count/duration, avg_w=energy/duration,
                wh=energy/3600, fps_ge_59_5_pct=100*fps_ok/duration,
                fps_ge_59_5_and_w_le_16_pct=100*both_ok/duration)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('battery')
    p.add_argument('game')
    p.add_argument('--start', type=float, default=60, help='seconds since battery logging began')
    p.add_argument('--end', type=float, default=math.inf)
    args = p.parse_args()
    try:
        result = summarize(args.battery, args.game, args.start, args.end)
    except (OSError, ValueError, KeyError) as err:
        p.error(str(err))
    for key, value in result.items():
        print(f'{key} = {value:.2f}')
