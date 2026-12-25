"""What the wake word network hears: 40 bands of loudness above the background, every 20 ms.

Must give the same numbers as main/audio/wake_words/wake_net.cc.
"""
import numpy as np

RATE, FFT, HOP, BANDS = 16000, 512, 320, 40
LOW_HZ, HIGH_HZ, POWER_FLOOR = 80, 7600, 1e4
FLOOR_RISE, FLOOR_FALL = 0.01, 0.1


def _bands():
    def to_mel(hz):
        return 2595 * np.log10(1 + hz / 700)

    edges = 700 * (10 ** (np.linspace(to_mel(LOW_HZ), to_mel(HIGH_HZ), BANDS + 2) / 2595) - 1)
    edges *= FFT / RATE
    bins = np.arange(FFT // 2 + 1)
    left, center, right = edges[:-2, None], edges[1:-1, None], edges[2:, None]
    rising, falling = (bins - left) / (center - left), (right - bins) / (right - center)
    return np.maximum(0, np.minimum(rising, falling)).astype(np.float32)


_BANDS = _bands()
_WINDOW = (0.5 - 0.5 * np.cos(2 * np.pi * np.arange(FFT) / FFT)).astype(np.float32)


def features(sound):
    """(clips, samples) or (samples,) at 16 kHz in 16-bit units -> (clips, frames, BANDS)"""
    sound = np.atleast_2d(np.asarray(sound, np.float32))
    frames = np.lib.stride_tricks.sliding_window_view(sound, FFT, axis=1)[:, ::HOP]
    spectrum = np.fft.rfft((frames * _WINDOW).astype(np.float32), axis=2)
    power = (spectrum.real ** 2 + spectrum.imag ** 2).astype(np.float32)
    level = np.log(power @ _BANDS.T + POWER_FLOOR)
    floor = level[:, 0].copy()
    out = np.empty_like(level)
    for frame in range(level.shape[1]):
        above = level[:, frame] - floor
        floor += np.where(above > 0, FLOOR_RISE, FLOOR_FALL) * above
        out[:, frame] = np.clip((level[:, frame] - floor) * 0.25, -1, 3)
    return out
