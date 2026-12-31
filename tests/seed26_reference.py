#!/usr/bin/env python3
import hashlib
import os
import re
import sys

ENGLISH_HEADER = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "Mnemonics", "english.h")
VECTOR_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data", "seed26_vectors.txt")
LEGACY_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data", "legacy25_vectors.txt")
TICKET_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data", "rescue_ticket_vectors.txt")
REJECT_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data", "seed26_rejects.txt")

WORD_COUNT = 1626
ENTROPY_WORDS = 24
VERSION_V1 = 1
CHECKSUM_TAG = b"fuego-seed26-checksum"
CURVE_ROOT_TAG = b"fuego-seed26-curve-root-v1"
SPEND_TAG = b"fuego-seed26-spend-v1"
VIEW_TAG = b"fuego-seed26-view-v1"
TICKET_DOMAIN = b"fuego-rescue-ticket-v1"
SPEND_KEY_25 = 1
CURVE_ROOT_26 = 2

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


def curve_root(seed):
    return hashlib.sha512(CURVE_ROOT_TAG + seed).digest()[:32]


def derive_scalar(tag, root):
    return int.from_bytes(hashlib.sha512(tag + root).digest(), "little") % L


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
    root = curve_root(seed)
    spend = derive_scalar(SPEND_TAG, root)
    view = derive_scalar(VIEW_TAG, root)
    return [
        seed.hex(),
        encode(seed, words).replace(" ", "-"),
        spend.to_bytes(32, "little").hex(),
        public_key(spend).hex(),
        view.to_bytes(32, "little").hex(),
        public_key(view).hex(),
        root.hex(),
    ]


def fixed_seeds():
    seeds = [bytes(32), bytes([0xFF] * 32), bytes(range(32)), bytes(range(31, -1, -1))]
    seeds.append(hashlib.sha256(b"fuego-seed26-test-vector-1").digest())
    seeds.append(hashlib.sha256(b"fuego-seed26-test-vector-2").digest())
    return seeds


def phrase_from_indices(indices, words):
    return "-".join(words[i] for i in indices)


def reject_vectors(words):
    base = entropy_indices(hashlib.sha256(b"fuego-seed26-test-vector-1").digest())
    valid = base + [VERSION_V1]
    valid.append(checksum_index(valid))
    rows = []
    for version in (0, 2, WORD_COUNT - 1):
        indices = base + [version]
        indices.append(checksum_index(indices))
        rows.append(("UnknownVersionWord", phrase_from_indices(indices, words)))
    both_wrong = base + [2]
    both_wrong.append((checksum_index(both_wrong) + 1) % WORD_COUNT)
    rows.append(("BadChecksum", phrase_from_indices(both_wrong, words)))
    oversized = [WORD_COUNT - 1] * ENTROPY_WORDS + [VERSION_V1]
    oversized.append(checksum_index(oversized))
    rows.append(("EntropyOutOfRange", phrase_from_indices(oversized, words)))
    shifted_checksum = valid[:-1] + [(valid[-1] + 1) % WORD_COUNT]
    rows.append(("BadChecksum", phrase_from_indices(shifted_checksum, words)))
    changed_entropy = list(valid)
    changed_entropy[3] = (changed_entropy[3] + 1) % WORD_COUNT
    rows.append(("BadChecksum", phrase_from_indices(changed_entropy, words)))
    swapped = list(valid)
    swapped[0], swapped[1] = swapped[1], swapped[0]
    rows.append(("BadChecksum", phrase_from_indices(swapped, words)))
    rows.append(("WrongWordCount", phrase_from_indices(valid[:-1], words)))
    rows.append(("WrongWordCount", phrase_from_indices(valid + [0], words)))
    unknown = phrase_from_indices(valid, words).split("-")
    unknown[5] = "notaseedword"
    rows.append(("UnknownWord", "-".join(unknown)))
    return rows


ROUND_CONSTANTS = [
    0x0000000000000001, 0x0000000000008082, 0x800000000000808A, 0x8000000080008000,
    0x000000000000808B, 0x0000000080000001, 0x8000000080008081, 0x8000000000008009,
    0x000000000000008A, 0x0000000000000088, 0x0000000080008009, 0x000000008000000A,
    0x000000008000808B, 0x800000000000008B, 0x8000000000008089, 0x8000000000008003,
    0x8000000000008002, 0x8000000000000080, 0x000000000000800A, 0x800000008000000A,
    0x8000000080008081, 0x8000000000008080, 0x0000000080000001, 0x8000000080008008,
]
ROTATIONS = [
    [0, 36, 3, 41, 18], [1, 44, 10, 45, 2], [62, 6, 43, 15, 61], [28, 55, 25, 21, 56], [27, 20, 39, 8, 14],
]
MASK64 = (1 << 64) - 1


def rotl(value, shift):
    return ((value << shift) | (value >> (64 - shift))) & MASK64 if shift else value


def keccak_f(lanes):
    for rc in ROUND_CONSTANTS:
        c = [lanes[x][0] ^ lanes[x][1] ^ lanes[x][2] ^ lanes[x][3] ^ lanes[x][4] for x in range(5)]
        d = [c[(x - 1) % 5] ^ rotl(c[(x + 1) % 5], 1) for x in range(5)]
        lanes = [[lanes[x][y] ^ d[x] for y in range(5)] for x in range(5)]
        b = [[0] * 5 for _ in range(5)]
        for x in range(5):
            for y in range(5):
                b[y][(2 * x + 3 * y) % 5] = rotl(lanes[x][y], ROTATIONS[x][y])
        lanes = [[b[x][y] ^ ((~b[(x + 1) % 5][y]) & b[(x + 2) % 5][y]) for y in range(5)] for x in range(5)]
        lanes[0][0] ^= rc
    return lanes


def keccak256(data):
    rate = 136
    padded = bytearray(data) + b"\x01"
    padded += b"\x00" * (-len(padded) % rate)
    padded[-1] |= 0x80
    lanes = [[0] * 5 for _ in range(5)]
    for offset in range(0, len(padded), rate):
        block = padded[offset:offset + rate]
        for i in range(rate // 8):
            lanes[i % 5][i // 5] ^= int.from_bytes(block[8 * i:8 * i + 8], "little")
        lanes = keccak_f(lanes)
    out = b"".join(lanes[i % 5][i // 5].to_bytes(8, "little") for i in range(4))
    return out


def legacy_view_scalar(spend):
    return int.from_bytes(keccak256(spend), "little") % L


def legacy25_words(spend, words):
    out = []
    for offset in range(0, 32, 4):
        w = int.from_bytes(spend[offset:offset + 4], "little")
        w1 = w % WORD_COUNT
        w2 = ((w // WORD_COUNT) + w1) % WORD_COUNT
        w3 = (((w // WORD_COUNT) // WORD_COUNT) + w2) % WORD_COUNT
        out.extend([words[w1], words[w2], words[w3]])
    prefixes = "".join(word[:3] for word in out).encode("utf-8")
    out.append(out[int.from_bytes(keccak256(prefixes)[:4], "little") % len(out)])
    return " ".join(out)


def rescue_ticket(network_id, kind, secret, vault_key):
    return keccak256(TICKET_DOMAIN + network_id.to_bytes(8, "little") + bytes([kind]) + secret + vault_key)


def ticket_vectors():
    secrets = [bytes(range(32)), hashlib.sha256(b"fuego-rescue-ticket-secret").digest()]
    vaults = [bytes(range(32, 64)), hashlib.sha256(b"fuego-rescue-ticket-vault").digest()]
    rows = []
    for network_id in (0, 0x0123456789ABCDEF, 2**64 - 1):
        for kind in (SPEND_KEY_25, CURVE_ROOT_26):
            for secret, vault in zip(secrets, vaults):
                ticket = rescue_ticket(network_id, kind, secret, vault)
                rows.append("\t".join(["%016x" % network_id, str(kind), secret.hex(), vault.hex(), ticket.hex()]))
    return rows


def main():
    words = load_words()
    legacy = []
    for seed in fixed_seeds()[:4]:
        view = legacy_view_scalar(seed)
        legacy.append("\t".join([seed.hex(), legacy25_words(seed, words).replace(" ", "-"),
                                 view.to_bytes(32, "little").hex(), public_key(view).hex()]))
    with open(LEGACY_FILE, "w", encoding="utf-8") as out:
        out.write("\n".join(legacy) + "\n")
    lines = ["\t".join(vector(seed, words)) for seed in fixed_seeds()]
    os.makedirs(os.path.dirname(VECTOR_FILE), exist_ok=True)
    with open(VECTOR_FILE, "w", encoding="utf-8") as out:
        out.write("\n".join(lines) + "\n")
    sys.stdout.write("wrote %d vectors to %s\n" % (len(lines), VECTOR_FILE))
    tickets = ticket_vectors()
    with open(TICKET_FILE, "w", encoding="utf-8") as out:
        out.write("\n".join(tickets) + "\n")
    sys.stdout.write("wrote %d ticket vectors to %s\n" % (len(tickets), TICKET_FILE))
    rejects = ["\t".join(row) for row in reject_vectors(words)]
    with open(REJECT_FILE, "w", encoding="utf-8") as out:
        out.write("\n".join(rejects) + "\n")
    sys.stdout.write("wrote %d reject vectors to %s\n" % (len(rejects), REJECT_FILE))


if __name__ == "__main__":
    main()
