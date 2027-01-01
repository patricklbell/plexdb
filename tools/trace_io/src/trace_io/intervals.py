def union(spans):
    out = []
    for start, end in sorted(spans):
        if out and start <= out[-1][1]:
            out[-1][1] = max(out[-1][1], end)
        else:
            out.append([start, end])
    return out


def total(spans):
    return sum(end - start for start, end in spans)


def combinations(window, groups):
    """Time in `window` by the set of groups active at once. All arguments are unions."""
    edges = [(t, step, -1) for span in window for t, step in zip(span, (1, -1))]
    edges += [(t, step, i) for i, group in enumerate(groups) for span in group for t, step in zip(span, (1, -1))]
    edges.sort()
    times, active, inside, last = {}, set(), False, None
    for t, step, i in edges:
        if inside and t > last:
            key = frozenset(active)
            times[key] = times.get(key, 0) + t - last
        last = t
        if i == -1:
            inside = step == 1
        elif step == 1:
            active.add(i)
        else:
            active.discard(i)
    return times
