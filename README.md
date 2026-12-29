> [!NOTE]
> **This is a personal fork.** It is [Thejuampi/tj-rdna4-hip](https://github.com/Thejuampi/tj-rdna4-hip) plus one small patch, and I keep it only for my own setup.
> Unless you specifically need that patch, please use the original repository. Development happens there and this fork may lag behind it.
>
> **The patch (only `src/server.cpp`, on top of upstream v0.9.0):** the engine serves one request at a time, so requests that arrive meanwhile now wait in a queue at the HTTP layer. A queued streaming request gets its SSE headers and a `: queued` comment every 5 seconds, so clients and proxies no longer time out and report HTTP 502 while waiting. The `[HTTP]` log line also shows the queue wait as `wait=`.

# tj-rdna4-hip

Native C++20 + HIP (`gfx1201`) inference engine for **Meta Muse-Glimmer-1.5-30B** with **DFlash-2** speculative decoding on a single **AMD Radeon RX 9070 XT (16 GB VRAM)** under Windows — running alongside the desktop/IDE with zero PCIe spill.

## Performance (RX 9070 XT 16 GB, Windows)

Model: `ISTA-DASLab/Muse-Glimmer-1.5-30B-GSQ-RCO-GGUF` (`IQ3_XXS`, 9.24 GiB GPU) + `dflash-Muse-Glimmer-1.5-30B-Q4_K.gguf` (1.66 GiB GPU).

| Workload | Speed | Notes |
|---|---:|---|
| **Prefill (short ctx)** | **2,225 tok/s** | `115.1 ms` / 256 tok |
| **Prefill (16K ctx)** | **1,986 tok/s** | `128.9 ms` / 256 tok (`1,884 tok/s` full 16K needle prompt) |
| **80K ctx (needle)** | **176.5 tok/s dec** | `1,653 tok/s` prefill (`12.83 GiB` VRAM w/ DFlash, `0.089 GiB` non-local) |
| **142K ctx (needle)** | **145.4 tok/s dec** | `1,473 tok/s` prefill (`13.03 GiB` VRAM w/ DFlash, `0.089 GiB` non-local; `30.1 ms` verify16) |
| **Code / edit (DFlash-2 + SAM)** | **419–628 tok/s** | `24.2 ms` verify16 (`736` launches), lossless exact match |
| **Tool calling (DFlash-2 + SAM)** | **218–382 tok/s** | Thinking → commentary → tool call |
| **Raw decode (original, no draft)** | **46.35 tok/s on prose** | `45.27 → 46.35 tok/s` (`+2.39%` vs v0.7.0, `631` launches + `V_FMA_MIX_F32`). [Benchmarks and Radeon GPU profiles](tests/RAW_DECODE.md) |
| **VRAM footprint (16K KV)** | **12.12 GiB** | Q8 paged full KV (`1.65 MiB/page`), `0.089 GiB` non-local, up to 295K ctx |

All **243 compiled kernels** report `0` VGPR/SGPR spills. **13/13 GGML formats** and paired projections match the reference GPU, and [bitwise comparisons](tests/RAW_DECODE.md) verify all 202,048 FP32 logits across `decode1`, sliding/ring attention boundaries, and `verify16` through `294,896` tokens.

## Switching conversations

The server keeps recent text conversations in host RAM while the model stays loaded. Returning to a chat reuses the longest matching saved prompt prefix and processes the remaining text. Clients keep sending the complete chat history as usual. The response reports the number of reused tokens in `usage.muse_cached`.

The default budget for inactive chats is 2,304 MiB. Set `--context-cache-mib 0` to disable this cache. Changing the loaded model or restarting the server clears it. [Measurements and test commands](tests/CHAT_SWITCH.md)

## Key Engineering

- **Zero-copy GGUF + load-time lane-major vectorized repacking (`B128/B64`):** eliminates 84–93% of VMEM load instructions across `Q3_K`, `Q2_K`, `IQ3_S`, `IQ3_XXS`, `IQ2_S`, and `Q8_0` with `+0 bytes` VRAM.
- **Direct-to-register B prefill (`64×256`):** packs FP16 activations directly into VGPRs with double-buffered `Ash` (16–24 KiB LDS) and a single workgroup-local barrier (zero `global_inv`).
- **Bit-exact packed `half2` + `V_FMA_MIX_F32` dequantization:** uses `v_perm_b32` + `v_pk_fma_f16` on RDNA4 WMMA paths, native `V_FMA_MIX_F32` mixed-precision IQ decode1, and 631-launch paired Q+K / Gate+V raw decode.
- **Fused 736-launch `verify16` + Byte-Aligned Suffix Automaton (`SAM`) + DFlash-2:** cuts `verify16` from 1,149 → 736 launches (`24.2 ms` @ 0K, `30.1 ms` @ 142K) with 16-query shared Q8 KV tiles, pairs DFlash-2 with a request-local byte-aligned SAM + edit drafter, and keeps DFlash resident at 142K via trim-first WDDM VRAM guarding.
- **DPP16 prefill attention:** replaces `__shfl_xor_sync` with 1-cycle RDNA4 `mov_dpp` and hoists persistent `Q` fragments outside the KV loop.
- **Native Muse-Glimmer-1.5 reasoning & OpenAI protocol parity:** supports native `<self> → <user>` multi-round reasoning on both plain and tool requests (`high=256`, `xhigh=512`, raised `self_budget` up to `8,192`/`12,288` tok), UTF-8 multi-byte SSE buffering, `response_format` JSON-schema instructions, and qualified namespaced tool routing — lifting 60-task hard deterministic accuracy from **`38.3% → 85.0%`** (`+46.7 pp`, exact McNemar `p = 1.9e-6`) on `glimmer 1.5` (`100%` on 16K multi-hop & tool reasoning, `91.7%` on competition math).
- **Native HIP Graph DFlash-2 drafter + OpenAI-compatible HTTP/SSE server:** zero-dependency Win32/Winsock2 server with BF16 host embeddings (0 VRAM) and automatic KV-pool VRAM guard.

## Build & Run (Windows + ROCm)

```powershell
# Build gfx1201 HSACO kernels + C++20 host binary
pwsh -File build.ps1

# Original Glimmer 1.5, raw decode with no draft, patch, or prompt lookup
.\build\tj-rdna4-hip.exe --model path\to\Muse-Glimmer-1.5-30B-GSQ-RCO-IQ3_XXS.gguf --no-spec --prompt "Write a scene at sea." --max-new 256

# Serve OpenAI-compatible API on http://127.0.0.1:8095/v1
.\build\tj-rdna4-hip.exe `
  --serve --host 127.0.0.1 --port 8095 `
  --model path\to\Muse-Glimmer-1.5-30B-GSQ-RCO-IQ3_XXS.gguf `
  --draft path\to\dflash-Muse-Glimmer-1.5-30B-Q4_K.gguf `
  --max-ctx 294912

# Run benchmark or quality gate
.\build\tj-rdna4-hip.exe --model path\to\model.gguf --bench --bench-pos 0
.\build\tj-rdna4-hip.exe --model path\to\model.gguf --draft path\to\draft.gguf --quality-gate --needles 16
```
