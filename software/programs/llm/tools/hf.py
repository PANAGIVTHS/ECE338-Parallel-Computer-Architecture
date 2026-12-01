#!/usr/bin/env python3
"""Hugging Face Llama checkpoints (SmolLM2) for the integer pipeline.

  hf.py export  <model dir> <weights.bin> [--seq N]
  hf.py compare <model dir> <weights.bin> [-p QUESTION] [-n N]

Reads config.json, model.safetensors (bf16/f16/f32) and tokenizer.json with
numpy and `tokenizers` only. Hugging Face rotates the pairs (j, j + hs/2) of a
head; the kernels rotate adjacent pairs (2j, 2j + 1), so the q and k rows are
permuted at export, as llama2.c's exporter does. `compare` asks the
instruct model a question with its chat template, greedily, in float, then
feeds the same tokens to the integer model (llm.py compare does the same for
TinyStories).
"""
from __future__ import annotations

import argparse
import json
import struct
import sys
import time
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import intmodel  # noqa: E402
import llama2c  # noqa: E402

SYSTEM = "You are a helpful AI assistant named SmolLM, trained by Hugging Face"


def read_safetensors(path: Path) -> dict[str, np.ndarray]:
    raw = path.read_bytes()
    n = struct.unpack_from("<Q", raw, 0)[0]
    header = json.loads(raw[8:8 + n])
    base = 8 + n
    out = {}
    for name, info in header.items():
        if name == "__metadata__":
            continue
        a, b = info["data_offsets"]
        buf = raw[base + a:base + b]
        dtype = info["dtype"]
        if dtype == "BF16":
            x = (np.frombuffer(buf, "<u2").astype(np.uint32) << 16).view(np.float32)
        elif dtype == "F16":
            x = np.frombuffer(buf, "<f2").astype(np.float32)
        elif dtype == "F32":
            x = np.frombuffer(buf, "<f4").copy()
        else:
            raise ValueError(f"{name}: dtype {dtype}")
        out[name] = x.reshape(info["shape"])
    return out


def interleave(w: np.ndarray, heads: int) -> np.ndarray:
    """Rows of each head from [first half, second half] to interleaved pairs."""
    dout, din = w.shape
    hs = dout // heads
    return w.reshape(heads, 2, hs // 2, din).transpose(0, 2, 1, 3).reshape(dout, din)


def byte_decoder() -> dict[str, int]:
    """GPT-2's bytes_to_unicode, inverted: a token's characters back to bytes."""
    bs = list(range(ord("!"), ord("~") + 1)) + list(range(ord("¡"), ord("¬") + 1)) + list(range(ord("®"), ord("ÿ") + 1))
    cs = bs[:]
    n = 0
    for b in range(256):
        if b not in bs:
            bs.append(b)
            cs.append(256 + n)
            n += 1
    return {chr(c): b for b, c in zip(bs, cs)}


def load(model_dir: str, seq: int):
    d = Path(model_dir)
    c = json.loads((d / "config.json").read_text())
    t = read_safetensors(d / "model.safetensors")
    dim, layers, heads, kv = c["hidden_size"], c["num_hidden_layers"], c["num_attention_heads"], c["num_key_value_heads"]
    tied = c.get("tie_word_embeddings", False)
    cfg = llama2c.Config(dim, c["intermediate_size"], layers, heads, kv, c["vocab_size"], seq, tied,
                         float(c.get("rope_theta", 10000.0)))
    p = "model.layers.{}."
    st = lambda f: np.stack([t[p.format(l) + f] for l in range(layers)])  # noqa: E731
    emb = t["model.embed_tokens.weight"]
    w = llama2c.Weights(
        emb=emb,
        rms_att=st("input_layernorm.weight"),
        wq=np.stack([interleave(t[p.format(l) + "self_attn.q_proj.weight"], heads) for l in range(layers)]),
        wk=np.stack([interleave(t[p.format(l) + "self_attn.k_proj.weight"], kv) for l in range(layers)]),
        wv=st("self_attn.v_proj.weight"),
        wo=st("self_attn.o_proj.weight"),
        rms_ffn=st("post_attention_layernorm.weight"),
        w1=st("mlp.gate_proj.weight"),
        w2=st("mlp.down_proj.weight"),
        w3=st("mlp.up_proj.weight"),
        rms_final=t["model.norm.weight"],
        wcls=emb if tied else t["lm_head.weight"])
    assert tied, "the export keeps one matrix for the embedding and the classifier"
    from tokenizers import Tokenizer
    tk = Tokenizer.from_file(str(d / "tokenizer.json"))
    dec = byte_decoder()
    pieces = []
    for i in range(cfg.vocab):
        s = tk.id_to_token(i) or ""
        pieces.append(bytes(dec[ch] for ch in s) if all(ch in dec for ch in s) else s.encode())
    tok = llama2c.Tokenizer(pieces, pieces, [0.0] * cfg.vocab)
    return cfg, w, tok, tk


CHAT_PREFIX = "<|im_start|>user\n"                   # no system message: 3 tokens instead of ~20
CHAT_SUFFIX = "<|im_end|>\n<|im_start|>assistant\n"


def chat(tk, question: str, system: bool = False) -> list[int]:
    head = f"<|im_start|>system\n{SYSTEM}<|im_end|>\n" if system else ""
    return tk.encode(head + CHAT_PREFIX + question + CHAT_SUFFIX, add_special_tokens=False).ids


def greedy(forward, prompt, n, seq, stop=(2,)):
    toks, pos = list(prompt), 0
    while len(toks) < min(len(prompt) + n, seq):
        logits = forward(toks[pos], pos)
        pos += 1
        if pos < len(toks):
            continue
        nxt = int(np.argmax(logits))
        if nxt in stop:
            break
        toks.append(nxt)
    return toks


def cmd_export(a):
    import bpe
    cfg, w, tok, tk = load(a.model, a.seq)
    byte_id, merges = bpe.tables(a.model)
    enc = lambda text: tk.encode(text, add_special_tokens=False).ids  # noqa: E731
    chat = {"byte_id": byte_id, "merges": merges, "prefix": enc(CHAT_PREFIX), "suffix": enc(CHAT_SUFFIX)}
    s = intmodel.export(cfg, w, tok, a.out, chat)
    print(f"{a.out}: {s['bytes']:,} bytes, dim {cfg.dim}, hidden {cfg.hidden}, {cfg.n_layers} layers, "
          f"{cfg.n_heads} heads ({cfg.n_kv_heads} kv), vocab {cfg.vocab}, seq {cfg.seq_len}, rope theta "
          f"{cfg.rope_theta:g}; max weight error {s['max_rel_weight_error']:.4f}")


def cmd_compare(a):
    cfg, w, tok, tk = load(a.model, a.seq)
    prompt = chat(tk, a.prompt, a.system)
    print(f"prompt: {len(prompt)} tokens")
    text = lambda ts: b"".join(tok.pieces[t] for t in ts).decode("utf-8", "replace")  # noqa: E731
    t0 = time.time()
    fm = llama2c.FloatModel(cfg, w)
    ref = greedy(fm.forward, prompt, a.n, cfg.seq_len)
    print(f"float ({time.time() - t0:.0f} s): {text(ref[len(prompt):])!r}")
    fm = llama2c.FloatModel(cfg, w)
    im = intmodel.IntModel(a.weights)
    agree, cos = 0, []
    for pos, t in enumerate(ref[:-1]):
        lf = fm.forward(t, pos)
        li = im.forward(t, pos) / 65536.0
        if pos >= len(prompt) - 1:
            agree += int(np.argmax(li) == np.argmax(lf))
            cos.append(float(lf @ li / (np.linalg.norm(lf) * np.linalg.norm(li) + 1e-30)))
    n = len(cos)
    print(f"integer on the float's answer: next token agrees {agree}/{n} ({100 * agree / max(n, 1):.1f} %), "
          f"logit cosine mean {np.mean(cos):.5f} min {min(cos):.5f}")
    im.reset()
    own = greedy(im.forward, prompt, a.n, cfg.seq_len)
    print(f"integer on its own: {text(own[len(prompt):])!r}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    e = sub.add_parser("export")
    e.add_argument("model")
    e.add_argument("out")
    e.add_argument("--seq", type=int, default=1024)
    c = sub.add_parser("compare")
    c.add_argument("model")
    c.add_argument("weights")
    c.add_argument("-p", "--prompt", default="What is the capital of France?")
    c.add_argument("-n", type=int, default=40)
    c.add_argument("--seq", type=int, default=1024)
    c.add_argument("--system", action="store_true", help="with the default system message")
    a = ap.parse_args()
    {"export": cmd_export, "compare": cmd_compare}[a.cmd](a)


if __name__ == "__main__":
    main()
