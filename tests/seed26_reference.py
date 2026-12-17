#!/usr/bin/env python3
import hashlib
import os
import re
import sys

ENGLISH_HEADER = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "Mnemonics", "english.h")
VECTOR_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data", "seed26_vectors.txt")

WORD_COUNT = 1626
ENTROPY_WORDS = 24
VERSION_V1 = 1
CHECKSUM_TAG = b"fuego-seed26-checksum"
SPEND_TAG = b"fuego-seed26-spend-v1"
VIEW_TAG = b"fuego-seed26-view-v1"

P = 2**255 - 19
L = 2**252 + 27742317777372353535851937790883648493
D = (-121665 * pow(121666, P - 2, P)) % P
I = pow(2, (P - 1) // 4, P)


def load_words():
    text = open(ENGLISH_HEADER, encoding="utf-8").read()
    body = text[text.index("English(): Base("):]
    words = re.findall(r'^\s*"([^"]+)",?\s*$', body, re.M)
    words = words[:WORD_COUNT]
    if len(words) != WORD_COUNT:
        raise SystemExit("word list has %d words" % len(words))
    return words


def entropy_indices(seed):
    n = int.from_bytes(seed, "big")
    digits = []
    for _ in range(ENTROPY_WORDS):
        n, r = divmod(n, WORD_COUNT)
        digits.append(r)
    assert n == 0
    return digits[::-1]


def checksum_index(indices):
    payload = b"".join(i.to_bytes(2, "big") for i in indices)
    head = hashlib.sha256(CHECKSUM_TAG + payload).digest()[:4]
    return int.from_bytes(head, "big") % WORD_COUNT


def encode(seed, words):
    indices = entropy_indices(seed) + [VERSION_V1]
    indices.append(checksum_index(indices))
    return " ".join(words[i] for i in indices)


def derive_scalar(tag, seed):
    return int.from_bytes(hashlib.sha512(tag + seed).digest(), "little") % L


def add(p, q):
    (x1, y1), (x2, y2) = p, q
    dxy = D * x1 * x2 * y1 * y2 % P
    x3 = (x1 * y2 + x2 * y1) * pow(1 + dxy, P - 2, P) % P
    y3 = (y1 * y2 + x1 * x2) * pow(1 - dxy, P - 2, P) % P
    return x3, y3


def scalar_mult(p, e):
    result = (0, 1)
    while e:
        if e & 1:
            result = add(result, p)
        p = add(p, p)
        e >>= 1
    return result


def base_point():
    y = 4 * pow(5, P - 2, P) % P
    x2 = (y * y - 1) * pow(D * y * y + 1, P - 2, P) % P
    x = pow(x2, (P + 3) // 8, P)
    if (x * x - x2) % P != 0:
        x = x * I % P
    if x % 2 != 0:
        x = P - x
    return x, y


def compress(point):
    x, y = point
    return (y | ((x & 1) << 255)).to_bytes(32, "little")


def public_key(scalar):
    return compress(scalar_mult(base_point(), scalar))


def vector(seed, words):
    spend = derive_scalar(SPEND_TAG, seed)
    view = derive_scalar(VIEW_TAG, seed)
    return [
        seed.hex(),
        encode(seed, words).replace(" ", "-"),
        spend.to_bytes(32, "little").hex(),
        public_key(spend).hex(),
        view.to_bytes(32, "little").hex(),
        public_key(view).hex(),
    ]


def fixed_seeds():
    seeds = [bytes(32), bytes([0xFF] * 32), bytes(range(32)), bytes(range(31, -1, -1))]
    seeds.append(hashlib.sha256(b"fuego-seed26-test-vector-1").digest())
    seeds.append(hashlib.sha256(b"fuego-seed26-test-vector-2").digest())
    return seeds


def main():
    words = load_words()
    lines = ["\t".join(vector(seed, words)) for seed in fixed_seeds()]
    os.makedirs(os.path.dirname(VECTOR_FILE), exist_ok=True)
    with open(VECTOR_FILE, "w", encoding="utf-8") as out:
        out.write("\n".join(lines) + "\n")
    sys.stdout.write("wrote %d vectors to %s\n" % (len(lines), VECTOR_FILE))


if __name__ == "__main__":
    main()
