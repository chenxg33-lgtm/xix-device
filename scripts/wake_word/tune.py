"""Adapts the wake word network to the voices of a household, with numpy alone.

Only the last two layers change. What the layers before them make of thousands of other voices and
hours of ordinary speech is in base.npz, so tuning takes little time and memory and does not forget
them.
"""
import numpy as np

import model
from features import HOP, RATE, features

STEP_SECONDS = 2 * HOP / RATE
LAST = 8  # the name may be recognized in any of the last steps of a clip
CLIP = int(3.4 * RATE)


def speech_bounds(sound):
    """(start, end) in samples of the loudest stretch of speech, None when there is none."""
    block = RATE // 50
    count = len(sound) // block
    if count < 10:
        return None
    blocks = np.asarray(sound[:count * block], np.float32).reshape(count, block)
    level = np.sqrt(np.mean((blocks - blocks.mean(axis=1, keepdims=True)) ** 2, axis=1))
    quiet = np.percentile(level, 20)
    loud = np.flatnonzero(level > max(quiet * 3, quiet + 40, level.max() * 0.08))
    if len(loud) == 0:
        return None
    # Pauses inside a name are short.
    parts = np.split(loud, np.flatnonzero(np.diff(loud) > 12) + 1)
    best = max(parts, key=lambda part: level[part].sum())
    return int(best[0]) * block, int(best[-1] + 1) * block


def _rms(sound):
    return float(np.sqrt(np.mean(np.square(sound, dtype=np.float64)))) + 1e-6


def _placed(rng, name, room):
    """The name shortly before the end of a clip, in a room that may be louder than it was."""
    out = np.resize(room, CLIP + len(room))[rng.integers(0, len(room)):][:CLIP].astype(np.float32)
    colour = rng.standard_normal(CLIP + 1).astype(np.float32)
    hiss = colour[1:] + rng.uniform(0, 0.95) * colour[:-1]
    out = out + hiss / _rms(hiss) * _rms(name) * 10 ** (-rng.uniform(8, 35) / 20)
    # Slightly faster or slower than it was said.
    speed = rng.uniform(0.9, 1.12)
    name = np.interp(np.arange(0, len(name) - 1, speed), np.arange(len(name)), name)
    end = CLIP - rng.integers(int(0.06 * RATE), int(0.36 * RATE))
    start = max(0, end - len(name))
    out[start:end] += name[len(name) - (end - start):]
    return np.clip(out * 10 ** rng.uniform(-0.6, 0.6), -32768, 32767)


def trunk(layers, sounds):
    """What the unchanged layers make of clips of equal length: (clips, steps, values)"""
    parts = [model.run(layers[:-2], features(sounds[at:at + 16]))
             for at in range(0, len(sounds), 16)]
    return np.concatenate(parts)


class Head:
    """The last two layers with ordinary weights."""

    def __init__(self, layers):
        hidden, score = layers[-2:]
        self.values = [(hidden.weight[:, 0] * hidden.scale[:, None]).T.astype(np.float32),
                       hidden.bias.astype(np.float32).copy(),
                       (score.weight[:, 0] * score.scale[:, None]).T.astype(np.float32),
                       score.bias.astype(np.float32).copy()]

    def __call__(self, x):
        a, b, c, d = self.values
        return (np.maximum(x @ a + b, 0) @ c + d)[..., 0]

    def gradients(self, x, slope):
        """For inputs (count, values) and the slope of the loss with respect to each score."""
        a, b, c, _ = self.values
        hidden = np.maximum(x @ a + b, 0)
        slope = slope[:, None]
        back = slope @ c.T * (hidden > 0)
        return [x.T @ back, back.sum(0), hidden.T @ slope, slope.sum(0)]

    def layers(self):
        a, b, c, d = self.values
        return [model.quantize(model.POINTWISE, a.T[:, None], b),
                model.quantize(model.POINTWISE, c.T[:, None], d)]


def _sigmoid(x):
    return 1 / (1 + np.exp(-np.clip(x, -30, 30)))


def alarms(scores, threshold):
    """How often a stream of scores would have woken the board, once per 1.5 s at most."""
    count, last = 0, -1000
    for step in np.flatnonzero(scores > threshold):
        if step - last > 1.5 / STEP_SECONDS:
            count += 1
        last = step
    return count


def tune(layers, base, names, others, rooms, progress=lambda share: True, rounds=1500, seed=0):
    """Returns (layers, threshold, report).

    names: recordings of the name; others: speech without it; rooms: background, 16-bit samples.
    base: base.npz. progress(share) may return False to stop, which raises InterruptedError.
    """
    rng = np.random.default_rng(seed)
    cut = []
    for sound in names:
        bounds = speech_bounds(sound)
        if bounds:
            margin = RATE // 20
            cut.append(np.asarray(sound[max(0, bounds[0] - margin):bounds[1] + margin // 2],
                                  np.float32))
    if len(cut) < 8:
        raise ValueError("too few usable recordings")
    rooms = [np.asarray(room, np.float32) for room in rooms if len(room) >= RATE] or [
        rng.standard_normal(RATE * 5).astype(np.float32) * 5]

    def step(share):
        if progress(share) is False:
            raise InterruptedError

    def positives(sounds, copies):
        clips = [_placed(rng, sound, rooms[rng.integers(len(rooms))])
                 for _ in range(copies) for sound in sounds]
        out = []
        for at in range(0, len(clips), 64):
            out.append(trunk(layers, np.stack(clips[at:at + 64]))[:, -LAST:])
            yield_share[0] += len(out[-1])
            step(0.5 * yield_share[0] / yield_share[1])
        return np.concatenate(out)

    def speech(sounds):
        """One long clip per recording, at three volumes."""
        parts = [trunk(layers, np.clip(sound[None] * gain, -32768, 32767))[0]
                 for sound in sounds if len(sound) > CLIP for gain in (0.4, 1, 2.5)]
        return np.concatenate(parts) if parts else np.empty((0, base["speech"].shape[1]))

    # Every fourth recording is kept out of training, to find out how good the result is.
    checked = cut[::4]
    learned = [sound for index, sound in enumerate(cut) if index % 4]
    yield_share = [0, len(learned) * 40 + len(checked) * 10]
    own = positives(learned, 40).astype(np.float32)
    check = positives(checked, 10).astype(np.float32)
    talk = speech([np.asarray(sound, np.float32) for sound in others])
    # The second half of the user's own talk is for checking as well.
    talk_train, talk_check = talk[:len(talk) // 2], talk[len(talk) // 2:]

    scale = float(base["scale"])
    general = base["names"].astype(np.float32) * scale
    negative = np.concatenate([base["speech"].astype(np.float32) * scale, talk_train,
                               np.repeat(talk_train, 4, axis=0)]).astype(np.float32)
    stream = np.concatenate([base["check"].astype(np.float32) * scale, talk_check])
    hours = len(stream) * STEP_SECONDS / 3600

    head, start = Head(layers), Head(layers)
    first, second = ([np.zeros_like(value) for value in head.values] for _ in range(2))
    for turn in range(1, rounds + 1):
        names_now = np.concatenate([own[rng.integers(0, len(own), 48)],
                                    general[rng.integers(0, len(general), 48)]])
        # Speech that sounds most like the name teaches the most.
        crowd = negative[rng.integers(0, len(negative), 1500)]
        hard = crowd[np.argpartition(-head(crowd), 300)[:300]]
        scores = head(names_now)
        best = scores.argmax(axis=1)
        good = names_now[np.arange(len(best)), best]
        slope = np.concatenate([(_sigmoid(scores.max(axis=1)) - 1) / len(good),
                                1.5 * _sigmoid(head(hard)) / len(hard)]).astype(np.float32)
        gradients = head.gradients(np.concatenate([good, hard]), slope)
        rate = 1e-3 * min(1, turn / 100) * (1 - 0.9 * turn / rounds)
        for index, (value, gradient) in enumerate(zip(head.values, gradients)):
            gradient = gradient + 1e-3 * (value - start.values[index])
            first[index] += 0.1 * (gradient - first[index])
            second[index] += 0.001 * (gradient ** 2 - second[index])
            value -= (rate * first[index] / (1 - 0.9 ** turn)
                      / (np.sqrt(second[index] / (1 - 0.999 ** turn)) + 1e-8))
        if turn % 50 == 0:
            step(0.5 + 0.5 * turn / rounds)

    def judge(layers_now):
        last = Head(layers_now)
        heard, scores = last(check).max(axis=1), last(stream)
        # As easy to wake as possible with at most one false alarm in the hours of speech and noise,
        # and never so easy that sounds not heard here would do.
        choices = np.arange(4, 12, 0.25)
        threshold = next((float(t) for t in choices if alarms(scores, t) <= 1), 12.0)
        return {"threshold": threshold, "found": float((heard > threshold).mean()),
                "alarms": alarms(scores, threshold), "hours": round(hours, 2)}

    tuned = list(layers[:-2]) + head.layers()
    after, before = judge(tuned), judge(layers)
    return tuned, after["threshold"], {
        "before": before, "after": after, "recordings": len(cut), "checked": len(checked)}
