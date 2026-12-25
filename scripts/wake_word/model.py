"""The wake word network as a file, and running it over whole recordings.

Layers: one convolution that moves two frames at a time, then pairs of a depthwise convolution over
time and a pointwise one that adds its result to its input, then two pointwise layers down to one
score. Must give the same numbers as main/audio/wake_words/wake_net.cc.
"""
import struct
from dataclasses import dataclass

import numpy as np

MAGIC = b"XWN1"
CONV, DEPTHWISE, POINTWISE_ADD, POINTWISE = range(4)


@dataclass
class Layer:
    kind: int
    weight: np.ndarray  # int8, conv: (output, step, input), depthwise: (step, output)
    scale: np.ndarray  # per output
    bias: np.ndarray  # per output

    @property
    def shape(self):
        """inputs, outputs, kernel"""
        if self.kind == DEPTHWISE:
            return self.weight.shape[1], self.weight.shape[1], self.weight.shape[0]
        outputs, kernel, inputs = self.weight.shape
        return inputs, outputs, kernel


def quantize(kind, weight, bias):
    """Rounds the weights of each output to 8 bits."""
    axes = (0,) if kind == DEPTHWISE else (1, 2)
    scale = np.maximum(np.abs(weight).max(axis=axes), 1e-9) / 127
    shaped = scale if kind == DEPTHWISE else scale[:, None, None]
    return Layer(kind, np.round(weight / shaped).astype(np.int8), scale.astype(np.float32),
                 np.asarray(bias, np.float32))


def save(path, layers, threshold):
    parts = [MAGIC, struct.pack("<If", len(layers), threshold)]
    for layer in layers:
        weight = layer.weight.tobytes()
        parts += [struct.pack("<4I", layer.kind, *layer.shape),
                  layer.scale.astype("<f4").tobytes(), layer.bias.astype("<f4").tobytes(),
                  weight + bytes(-len(weight) % 4)]
    with open(path, "wb") as out:
        out.write(b"".join(parts))


def load(path):
    with open(path, "rb") as source:
        data = source.read()
    count, threshold = struct.unpack_from("<If", data, 4)
    if data[:4] != MAGIC:
        raise ValueError(f"{path} is not a wake word model")
    at, layers = 12, []
    for _ in range(count):
        kind, inputs, outputs, kernel = struct.unpack_from("<4I", data, at)
        at += 16
        scale, bias = np.frombuffer(data, "<f4", outputs * 2, at).reshape(2, outputs)
        at += outputs * 8
        shape = (kernel, outputs) if kind == DEPTHWISE else (outputs, kernel, inputs)
        size = int(np.prod(shape))
        layers.append(Layer(kind, np.frombuffer(data, np.int8, size, at).reshape(shape),
                            scale, bias))
        at += (size + 3) // 4 * 4
    return layers, threshold


def run(layers, x):
    """(clips, frames, bands) -> (clips, steps, outputs of the last of these layers)"""
    skip = None
    for index, layer in enumerate(layers):
        kernel = layer.shape[2]
        weight = layer.weight.astype(np.float32)
        if layer.kind == DEPTHWISE:
            skip = x[:, kernel - 1:]
            view = np.lib.stride_tricks.sliding_window_view(x, kernel, axis=1)
            x = np.einsum("btck,kc->btc", view, weight * layer.scale) + layer.bias
            continue
        weight = weight * layer.scale[:, None, None]
        if layer.kind == CONV:
            view = np.lib.stride_tricks.sliding_window_view(x, kernel, axis=1)[:, ::2]
            x = np.einsum("btck,okc->bto", view, weight, optimize=True)
        else:
            x = x @ weight[:, 0].T
        x = x + layer.bias
        if layer.kind == POINTWISE_ADD:
            x = x + skip
        # The score itself, the only layer with one output, may be negative.
        x = x if layer.shape[1] == 1 else np.maximum(x, 0)
    return x
