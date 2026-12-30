> [!NOTE]
> **This is a personal fork.** It is [Thejuampi/tj-rdna4-hip](https://github.com/Thejuampi/tj-rdna4-hip) plus one small patch, and I keep it only for my own setup.
> Unless you specifically need that patch, please use the original repository. Development happens there and this fork may lag behind it.
>
> **The patch (only `src/server.cpp`, on top of upstream v1.1.0):** the engine serves one request at a time, so requests that arrive meanwhile now wait in a queue at the HTTP layer. A queued streaming request gets its SSE headers and a `: queued` comment every 5 seconds, so clients and proxies no longer time out and report HTTP 502 while waiting. The `[HTTP]` log line also shows the queue wait as `wait=`.

# tj-rdna4-hip

Native C++20 + HIP (`gfx1201`) inference engine for **Meta Muse-Glimmer-1.5-30B** with **DFlash-2** speculative decoding on a single **AMD Radeon RX 9070 XT (16 GB VRAM)** under Windows — running alongside the desktop/IDE with zero PCIe spill.

## Performance (RX 9070 XT 16 GB, Windows)

Model: `ISTA-DASLab/Muse-Glimmer-1.5-30B-GSQ-RCO-GGUF` (`IQ3_XXS`, 9.24 GiB GPU) + `dflash-Muse-Glimmer-1.5-30B-Q4_K.gguf` (1.66 GiB GPU).

| Workload | Speed | Notes |
|---|---:|---|
| **Prefill (short ctx)** | **2,255 tok/s** | `113.52 ms` / 256 tok (`4`-wave `64×64` direct-B GEMM across 174 projections) |
| **Prefill (16K ctx)** | **2,024 tok/s** | `126.48 ms` / 256 tok (`1,913 tok/s` full 16K needle prompt) |
| **80K ctx (needle)** | **179.5 tok/s dec** | `1,687 tok/s` prefill (`162.10 ms` / 256 tok; `12.83 GiB` VRAM w/ DFlash, `0.090 GiB` non-local) |
| **142K ctx (needle)** | **153.8 tok/s dec** | `1,505 tok/s` prefill (`197.07 ms` / 256 tok; `13.03 GiB` VRAM w/ DFlash, `0.090 GiB` non-local; `29.27 ms` verify16) |
| **Persistent NVMe KV restore** | **37.8×–126.1× TTFT** | `16K`: `8.55s → 0.23s` (`37.8×`), `80K`: `48.49s → 0.53s` (`92.3×`), `142K`: `96.58s → 0.77s` (`126.1×`); `202,048` logits bitwise exact across process restarts |
| **Code / edit (DFlash-2 + SAM)** | **425–628 tok/s** | `23.52 ms` verify16 (`685` launches), `4.60–5.37 ms` propose15 (`89` launches), lossless exact match |
| **Tool calling (DFlash-2 + SAM)** | **217–391 tok/s** | Thinking → commentary → tool call |
| **Sampled decode (`T=0.35–1.0`, K=64, P=0.95)** | **77.8–79.6 tok/s** | **2.0×** vs non-speculative (`39.8 → 79.6 tok/s`, `--spec-sample=wmma` with `14 KiB` GPU top-128 readback, exact target distribution) |
| **Raw decode (original, no draft)** | **47.51 tok/s** | `21.05 ms` @ 0K, `44.41 tok/s` @ 80K, `42.64 tok/s` @ 142K (`631` launches, `0 global_inv`, `V_FMA_MIX_F32`). [Benchmarks and Radeon GPU profiles](tests/RAW_DECODE.md) |
| **Patched (`GLMDLT01`) raw / verify16** | **45.88 tok/s raw** | `+7.1%` raw decode (`699` launches), `24.34–29.72 ms` verify16 (`758` launches, `-2.2 to -3.25 ms` full cycle vs v0.9.0) |
| **VRAM footprint (16K KV)** | **12.12 GiB** | Q8 paged full KV (`1.65 MiB/page`), `0.090 GiB` non-local, up to 295K ctx |

All **261 compiled kernels** (`260` main + `1` weight-delta) pass `build\audit_hsaco.exe` with **`0` VGPR/SGPR spills**, **`0` private bytes**, and **`0` `global_inv`** across all hot graphs. **13/13 GGML formats** (raw, paired, and `--verify16`) pass GPU reference checks, and all 5 quality gates (`6/6` at `16K/80K` + `142K` needle on Base and patched `GLMDLT01`) pass with `NON_LOCAL = 0.090 GiB`.

## Switching conversations

The server keeps recent text conversations in host RAM while the model stays loaded. Returning to a chat reuses the longest matching saved prompt prefix and processes the remaining text. Clients keep sending the complete chat history as usual. The response reports the number of reused tokens in `usage.muse_cached`.

The default budget for inactive chats is 2,304 MiB. Set `--context-cache-mib 0` to disable this cache. Changing the loaded model or restarting the server clears it. [Measurements and test commands](tests/CHAT_SWITCH.md)

## Persistent NVMe KV Page Cache

Pass `--kv-cache-dir <path>` (optional `--kv-cache-mib <N>`, default `8192`) to persist inactive and shutdown KV prefixes across server restarts, model swaps, and shared-prefix sessions:

- **Content-addressed immutable 256-token pages (`1.65 MiB` each):** chained SHA-256 keyed by `(model + patch + KV mode + draft + prefix tokens)` — each page is written once, avoiding `~98.8%` of redundant page writes on continuations and sharing common prefixes across sessions.
- **Zero extra VRAM, zero external dependencies:** lazy flush on RAM eviction or clean shutdown, atomic `.tmp` renames, CRC-32C/SHA-256 validation with safe fallback on damage, and LRU eviction with orphan page GC.

## Key Engineering

- **Zero-copy GGUF + load-time lane-major vectorized repacking (`B128/B64`):** eliminates 84–93% of VMEM load instructions across `Q3_K`, `Q2_K`, `IQ3_S`, `IQ3_XXS`, `IQ2_S`, and `Q8_0` with `+0 bytes` VRAM.
- **4-wave `64×64` direct-to-register B prefill (`174` projections) + split-K WMMA FlashAttention-2:** halves logical LDS A reads across plain, `direct_silu`, and `direct_sig` `IQ3_XXS`/`IQ3_S`/`IQ2_S` prefill GEMMs (`-1.2 ms`), paired with double-buffered split-K `prefill_wmma_attn` (`-2.9 ms` @ 142K, `-8.38%` better Q8 RMS, `7.7e-15` needle precision).
- **Bit-exact `V_FMA_MIX_F32` raw decode (`631` Base / `699` patched launches, `0 global_inv`):** extends mixed-precision `V_FMA_MIX_F32` across `IQ3_XXS`, `IQ3_S`, `IQ2_S`, `IQ4_XS`, `IQ1_S`, `IQ1_M`, and `Q8_0` (paired & standalone), with `0 B` LDS sliding decode attention and `192`-VGPR Q8 decode attention.
- **Fused `685`-launch Base / `758`-launch patched `verify16` + `89`-launch DFlash-2 + Byte-Aligned `SAM`:** double-buffered `lc_attn_ver16_q8` & `lc_attn_ver16_slide`, paired `Q8_0` K/V (`-52` launches), paired-codebook `IQ4_XS` `lm_head`, 2-pass argmax, exact HIP graphs for `inject(1..16)`, and `114 → 89` launch DFlash `propose15` (`-10.9%` @ 16K, `-9.8%` @ 80K).
- **Fast WMMA Target-First Sampled Speculation (`--spec-sample=wmma`):** runs `verify16` with two `0`-VRAM-overhead GPU radix top-128 kernels (`14.06 KiB` D2H) and an exact full-logit fallback when penalties/masks apply, doubling sampled throughput (`39.8 → 79.6 tok/s`) with exact target distribution.
- **Native Muse-Glimmer-1.5 reasoning & hardened OpenAI/ATEM serving:** `<self> → <user>` multi-round reasoning with `min(2048, max(512, remaining/4))` answer reserve (**`0` truncations**, lifting 60-task hard deterministic accuracy from **`38.3% → 85.0%`** on `glimmer 1.5` and up to **`93.3%`** with `GLMDLT01` patch), plus **230/230** passing CPU protocol, Winsock, UTF-8 streaming, stop-sequence, multi-tool ATEM, disconnect cancellation, and KV-prefix replay regression tests.
- **Native C++20 HSACO/ISA spill auditor (`build\audit_hsaco.exe`):** verifies ELF kernel descriptors, `0/0` VGPR/SGPR spills, and `0 global_inv` in ~3 ms.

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
