<div align="center">

# whisper.blood

**Offline Whisper speech-to-text written from scratch in [Blood `0.0.22`](https://github.com/anomalyco/blood/releases/tag/v0.0.22) and Apple Metal**

Unmodified `whisper.cpp` weights · **403 KB** binary · **8-lane** batched decoding · **24 min of speech in 6.4 s** on a fanless M4 Air (**223× real-time**) · Zero `.Net` capability

<p>
  <a href="https://github.com/Heman10x-NGU/whisper.blood/stargazers"><img src="https://img.shields.io/github/stars/Heman10x-NGU/whisper.blood?style=flat-square&color=E81728" alt="GitHub stars"></a>
  <img src="https://img.shields.io/badge/Blood-0.0.22-E81728?style=flat-square" alt="Blood 0.0.22">
  <img src="https://img.shields.io/badge/Apple_Silicon-Metal-111111?style=flat-square" alt="Apple Silicon Metal">
  <img src="https://img.shields.io/badge/binary-403_KB-E81728?style=flat-square" alt="403 KB binary">
  <img src="https://img.shields.io/badge/speed-223x_realtime-E81728?style=flat-square" alt="223x real-time">
  <img src="https://img.shields.io/badge/network-zero_.Net_cap-111111?style=flat-square" alt="Zero network capability">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue?style=flat-square" alt="MIT License"></a>
</p>

<p>
  <a href="#quick-start"><b>Quick Start</b></a> ·
  <a href="#benchmarks"><b>Benchmarks</b></a> ·
  <a href="#accuracy"><b>Accuracy</b></a> ·
  <a href="#zero-network-access"><b>Zero Network</b></a> ·
  <a href="CONTRIBUTING.md"><b>Contribute</b></a> ·
  <a href="https://github.com/sponsors/Heman10x-NGU"><b>Sponsor</b></a>
</p>

<p>
  <b>Leave a star if you like it ⭐</b><br>
  PRs welcome for <b>multilingual / large-v3-turbo</b>, <b>quantized weights</b>, <b>M1/M2/M3 Macs</b>, <b>beam search</b>, and <b>CUDA/Linux</b>.
</p>

<p>
  <img src="assets/launch_preview.gif" alt="whisper.blood launch demo" width="760">
</p>

</div>

---

`whisper.blood` is an English speech-to-text engine for Apple Silicon written in [Blood `0.0.22`](https://github.com/anomalyco/blood/releases/tag/v0.0.22) and custom Metal shaders (2,631 lines of Blood + Metal, plus a 236-line Objective-C Metal bridge; zero C++, zero Python, zero PyTorch). It loads the unmodified `ggml-base.en.bin` and `ggml-small.en.bin` weight files from `whisper.cpp`, compiles to a **403 KB** binary (`402,938` bytes, weights separate), and has zero network access enforced by the compiler.

## Quick start

Requires either:
- **macOS:** Apple Silicon Mac (tested on M4) on macOS 15+, Xcode Command Line Tools, and [Blood `0.0.22`](https://github.com/anomalyco/blood/releases/tag/v0.0.22).
- **Linux (including Omarchy / Arch):** A Vulkan 1.3 compute GPU with FP16, `bufferDeviceAddress`, and wave32 subgroup support (tested on AMD Radeon 890M / RADV on Omarchy Linux), `libvulkan.so` (`vulkan-icd-loader` + GPU driver such as `vulkan-radeon`), `clang`, and [Blood `0.0.22`](https://github.com/anomalyco/blood/releases/tag/v0.0.22). To recompile GLSL shaders in `src/kernels_vk/` after editing, run `bash scripts/compile_vk_shaders.sh` (requires `glslc` from `shaderc`).

```sh
# 1. Install Blood 0.0.22
curl -fsSL https://github.com/anomalyco/blood/raw/v0.0.22/tools/install/install.sh -o install.sh
sh install.sh --version 0.0.22
export PATH="$HOME/.blood/bin:$PATH"

# 2. Clone, build, and download base.en (148 MB) + a sample WAV
git clone https://github.com/Heman10x-NGU/whisper.blood && cd whisper.blood
blood build wb.main --release -o whisper_blood
./whisper_blood selfcheck

mkdir -p models audio
curl -fL -o models/ggml-base.en.bin \
  https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-base.en.bin
curl -fL -o audio/jfk.wav \
  https://github.com/ggml-org/whisper.cpp/raw/master/samples/jfk.wav

# 3. Transcribe
./whisper_blood transcribe models/ggml-base.en.bin audio/jfk.wav
```

Input must be 16 kHz mono 16-bit PCM WAV. Convert any audio or video file with `ffmpeg`:

```sh
ffmpeg -i talk.mp3 -ar 16000 -ac 1 -c:a pcm_s16le talk.wav
./whisper_blood transcribe models/ggml-base.en.bin talk.wav --srt     # or --json, --stats, --lanes N
```

---

## Why it is faster

Whisper's decoder is memory-bandwidth-bound: on a single stream, the GPU reads ~116 MB of weights off memory just to output one token, leaving most of the GPU idle.

`whisper.blood` cuts long recordings into up to **8 lanes** at the **quietest 200 ms silence pause** within 5 seconds of an even split, then decodes all 8 lanes together on a single weight read:

- **3.0× faster** than `whisper.cpp` greedy on long recordings at the same WER (**3.41%** vs **3.37%**).
- **1.8× faster** than `whisper.cpp -p 4` without the split-boundary accuracy hit (**3.41%** vs **4.18%** WER, since `-p 4` splits blindly).
- On a single 30 s clip there is only 1 lane, so the gain over `whisper.cpp` greedy is **1.26×** (`1.37 s` vs `1.72 s`).

The Metal kernels use FP16 weights and FP32 math. The encoder runs one 30 s window per command buffer (it is compute-bound, so batching does not help there); the speedup comes from batching the decoder.

---

## Benchmarks

Measured on an **Apple M4 MacBook Air** (16 GB, fanless, macOS 27.2.1 / 27.3.1, AC power) with `bench/run_bench.py` on the exact same weights and WAV files: three LibriSpeech `test-clean` speakers (`1284`, `1995`, `260`) at 30 s, 240 s, and full length (~476 s each, 23.9 min total). All times are **whole-process wall time** (start to exit). Raw JSON logs are in `bench/results/`.

`whisper.cpp` is v1.9.6 with Metal and flash attention (`greedy`: `-bs 1 -bo 1 -nf -mc 0`, `-p 4`: greedy with 4 processors, `default`: beam search + temperature fallback). OpenAI Whisper runs `transcribe(temperature=0.0, condition_on_previous_text=False, language="en")`.

### `base.en`

| Metric (total of 3 files) | `whisper.blood` | `whisper.cpp` greedy | `whisper.cpp -p 4` | `whisper.cpp` default | OpenAI CPU FP32 | OpenAI GPU FP16 |
|---|---:|---:|---:|---:|---:|---:|
| 3 × 30 s clips | **1.37 s** | 1.72 s (1.26×) | 1.79 s (1.31×) | 2.02 s (1.48×) | 5.64 s (4.12×) | 6.71 s (4.91×) |
| 3 × 240 s clips | **3.97 s** | 10.22 s (2.58×) | 6.56 s (1.65×) | 12.66 s (3.19×) | 20.34 s (5.13×) | 22.82 s (5.75×) |
| 3 full files (~23.9 min total) | **6.42 s** | 19.18 s (**2.99×**) | 11.70 s (**1.82×**) | 24.25 s (**3.78×**) | 36.74 s (**5.72×**) | 41.18 s (**6.42×**) |
| Peak RAM (full files) | **304 MB** | 373 MB | 503 MB | 469 MB | 1,216 MB | 1,117 MB |
| `transcribe()` only (full files) | n/a | n/a | n/a | n/a | 33.67 s | 37.03 s |
| WER (5 full files, 6,825 words) | **3.41%** | 3.37% | 4.18% | **3.12%** | 3.41% | 3.47% |

### `small.en`

| Metric (total of 3 files) | `whisper.blood` | `whisper.cpp` greedy | `whisper.cpp -p 4` | `whisper.cpp` default | OpenAI CPU FP32 | OpenAI GPU FP16 |
|---|---:|---:|---:|---:|---:|---:|
| 3 × 30 s clips | **3.14 s** | 11.43 s (3.64×) | 7.55 s (2.40×) | 4.79 s (1.52×) | 19.60 s (6.23×) | 14.53 s (4.62×) |
| 3 × 240 s clips | **12.88 s** | 59.76 s (4.64×) | 23.61 s (1.83×) | 42.29 s (3.28×) | 51.33 s (3.99×) | 55.15 s (4.28×) |
| 3 full files (~23.9 min total) | **22.43 s** | 52.74 s (**2.35×**) | 52.90 s (**2.36×**) | 124.80 s (**5.56×**) | 142.63 s (**6.36×**) | 101.35 s (**4.52×**) |
| Peak RAM (full files) | 954 MB | **806 MB** | 1,098 MB | 983 MB | 2,582 MB | 1,896 MB |

### Startup & binary size

| Metric (`base.en`, `jfk.wav`) | `whisper.blood` | `whisper.cpp` greedy | `whisper.cpp -p 4` | `whisper.cpp` default | OpenAI CPU FP32 | OpenAI GPU FP16 |
|---|---:|---:|---:|---:|---:|---:|
| Warm launch (median of 10) | **0.225 s** | 0.303 s | 0.451 s | 0.326 s | 1.467 s | 1.726 s |
| Binary / runtime footprint | **403 KB** | 8.72 MB | 8.72 MB | 8.72 MB | 796 MB | 796 MB |

First launch of a fresh `whisper_blood` copy: `0.48 s`. Exact sizes: `402,938` bytes (`whisper_blood`), `8,719,784` bytes (`whisper-cli` + non-system dylibs), `795,988,604` bytes (OpenAI Whisper Python env).

<details>
<summary><b>Benchmark notes (ranges, small.en load bursts, ANEForge)</b></summary>

- `base.en` comes from a quiet-machine 5-round run (`bench/results/full-20261226T213259Z.json`, tight ranges `6.36–6.48 s`, zero thermal throttling; unfiltered 5-round medians match within 2%).
- `small.en` (`bench/results/full-20261226T010403Z.json`) ran earlier while other apps spiked load occasionally, so single runs have wide ranges (`21.82–52.39 s` for `whisper.blood`, `49.39–103.19 s` for `whisper.cpp` greedy, `99.92–351.40 s` for OpenAI GPU).
- `whisper.cpp` also supports running its encoder on the Apple Neural Engine via ANEForge (PR #3905, merged in v1.9.6), reporting 12.2 ms/window on `base` vs ~40.5 ms on GPU here. That path requires the external `aneforge` Python package (private Apple frameworks) and an exported encoder, and was not tested here.

</details>

---

## Accuracy

- **WER (`base.en`):** **3.41%** across 5 full LibriSpeech `test-clean` files (6,825 words, OpenAI `EnglishTextNormalizer`), matching OpenAI CPU FP32 (**3.41%**) and OpenAI's decoder on the same lane windows (**3.43%**). `whisper.cpp` default beam search gets **3.12%** if you want max accuracy over speed.
- **Token-for-token parity:** `jfk.wav` matches OpenAI's token IDs exactly on both models. Across 3 full 8-min `base.en` files, **68 of 69 windows** output identical token IDs to OpenAI (the 1 difference was a `<0.0001` log-probability tie). Across two 240 s `small.en` files, **31 of 31 windows** are token-identical (no separate WER run was done for `small.en`).

---

## Zero network access

`src/package.blood` only declares `[.Env, .Fs, .Stdio]` (no `.Net` capability), so the Blood compiler rejects network calls in engine code. Because the 236-line Objective-C Metal bridge (`src/metal_bridge.m`) sits outside Blood's capability checker, `bash tests/check_no_net.sh` checks both layers:

1. Calling `std.sys.Net` in `tests/no_net/` fails to compile (and no manifest declares `.Net`).
2. `src/metal_bridge.m` and `.h` only include Metal, Foundation, and standard C headers.
3. `nm -u whisper_blood` has **0** `socket`, `connect`, `getaddrinfo`, `nw_`, `CFNetwork`, or `NSURL` symbols.
4. Running under `sandbox-exec` with `(deny network*)` gives byte-identical output.

---

## Running tests & benchmarks

```sh
bash tests/get_data.sh    # downloads models, LibriSpeech test-clean, and builds whisper.cpp v1.9.6
blood check
blood test src
bash tests/check_no_net.sh
bash tests/py.sh tests/check_tokens.py lanes base.en audio/jfk.wav audio/1284.wav audio/1995.wav audio/260.wav
bash tests/py.sh tests/check_wer.py base.en
bash tests/py.sh bench/run_bench.py --quick
```

---

## Current limits

v1 supports English-only `base.en` and `small.en` (FP16 weights, greedy decoding, 16 kHz mono WAV, 1 to 8 lanes, Apple Silicon Metal). No multilingual models, quantized weights, beam search, word timestamps, live mic streaming, or HTTP server yet. See [docs/NOTES.md](docs/NOTES.md) for M4 Metal profiling numbers and numerical precision notes.

## Contributing

PRs are welcome. The whole engine is under 3,000 lines, so it is easy to jump into. See **[CONTRIBUTING.md](CONTRIBUTING.md)** for the PR checklist and open areas.

If `whisper.blood` is useful to you, leave a star on the repo or [sponsor development on GitHub](https://github.com/sponsors/Heman10x-NGU).

More in Blood: [llama.blood](https://github.com/Heman10x-NGU/llama.blood) · [bloodgate](https://github.com/Heman10x-NGU/bloodgate)

## License

MIT. See [LICENSE](LICENSE) and [THIRD_PARTY.md](THIRD_PARTY.md).
OpenAI Whisper (MIT), `whisper.cpp` (MIT), and LibriSpeech (CC BY 4.0).
