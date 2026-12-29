// 示範圖（--snapshot）與自我測試（--selftest）共用的工具：內附的測試圖、模擬電台收到的音訊、示範影片、存圖片檔。
// 影像與瀑布圖都是核心真的算出來的，這裡只負責準備輸入。
import Accelerate
import AVFoundation
import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

enum Demo {
    /// 供手動測試通知使用的 192 × 144 RGB 色條，中間標示 TEST，不取用接收記錄。
    static func notificationTestBars() -> [UInt8] {
        let width = 192, height = 144
        let glyphs = [[31, 4, 4, 4, 4, 4, 4], [31, 16, 16, 30, 16, 16, 31], [31, 16, 16, 31, 1, 1, 31], [31, 4, 4, 4, 4, 4, 4]]
        var rgb = [UInt8]()
        rgb.reserveCapacity(width * height * 3)
        for y in 0..<height {
            for x in 0..<width {
                if (48..<96).contains(y) {
                    let row = (y - 51) / 6, col = (x - 27) / 6
                    let ink = (51..<93).contains(y) && (27..<165).contains(x) && col % 6 < 5
                        && (glyphs[col / 6][row] & (16 >> (col % 6))) != 0
                    let level: UInt8 = ink ? 255 : 16
                    rgb.append(contentsOf: [level, level, level])
                } else {
                    let stripe = 7 - x / 24
                    rgb.append(contentsOf: [stripe & 2 != 0 ? 211 : 36, stripe & 4 != 0 ? 211 : 36, stripe & 1 != 0 ? 211 : 36])
                }
            }
        }
        return rgb
    }

    /// bundle 裡的測試圖（96×72 的 PPM）：coffee、rocket、cat。
    static func testImage(_ name: String) -> Data? {
        guard let url = Bundle.main.url(forResource: name, withExtension: "ppm"), let data = try? Data(contentsOf: url) else { return nil }
        return parsePPM(data)
    }

    /// 一張 96×72 的畫面每個像素重複整數倍，放大成 size（模式 4–7 與 15 的 192×144 是兩倍）。已經是那個大小就原樣回傳；
    /// 不是 96×72 的整數倍時回傳 nil。核心的測試（core/tests/test_images.hpp）也是這樣放大測試圖的。
    static func enlarge(_ rgb: Data, to size: PictureSize) -> Data? {
        if rgb.count == size.rgbBytes { return rgb }
        let times = size.scale, width = NBTV.imageWidth, height = NBTV.imageHeight
        guard rgb.count == NBTV.rgbBytes, size.width == width * times, size.height == height * times else { return nil }
        var out = Data(count: size.rgbBytes)
        out.withUnsafeMutableBytes { raw in
            let dst = raw.bindMemory(to: UInt8.self)
            rgb.withUnsafeBytes { source in
                let src = source.bindMemory(to: UInt8.self)
                for y in 0..<size.height {
                    for x in 0..<size.width {
                        let from = 3 * ((y / times) * width + x / times), to = 3 * (y * size.width + x)
                        dst[to] = src[from]
                        dst[to + 1] = src[from + 1]
                        dst[to + 2] = src[from + 2]
                    }
                }
            }
        }
        return out
    }

    /// 二進位 PPM（P6、96×72、最大值 255）→ RGB。
    static func parsePPM(_ data: Data) -> Data? {
        var fields: [String] = []
        var index = 0
        var token = ""
        // 表頭有四個以空白分隔的欄位：P6、寬、高、最大值；之後隔一個空白字元就是像素
        while index < data.count, fields.count < 4 {
            let c = data[index]
            index += 1
            if c == UInt8(ascii: "#") {
                while index < data.count, data[index] != UInt8(ascii: "\n") { index += 1 }
            } else if c == 32 || c == 10 || c == 13 || c == 9 {
                if !token.isEmpty {
                    fields.append(token)
                    token = ""
                }
            } else {
                token.append(Character(UnicodeScalar(c)))
            }
        }
        guard fields == ["P6", String(NBTV.imageWidth), String(NBTV.imageHeight), "255"], data.count - index >= NBTV.rgbBytes else { return nil }
        return data.subdata(in: index..<(index + NBTV.rgbBytes))
    }

    /// 可重現的亂數（示範圖每次算出來都一樣）。
    struct Random {
        private var state: UInt64

        init(seed: UInt64) { state = seed }

        mutating func next() -> UInt64 {
            state &+= 0x9E37_79B9_7F4A_7C15
            var z = state
            z = (z ^ (z >> 30)) &* 0xBF58_476D_1CE4_E5B9
            z = (z ^ (z >> 27)) &* 0x94D0_49BB_1331_11EB
            return z ^ (z >> 31)
        }

        mutating func uniform() -> Double { Double(next() >> 11) / 9007199254740992.0 }

        mutating func gauss() -> Double {
            let u1 = max(uniform(), 1e-300), u2 = uniform()
            return (-2 * log(u1)).squareRoot() * cos(2 * .pi * u2)
        }
    }

    static func power(_ samples: [Float]) -> Double {
        guard !samples.isEmpty else { return 0 }
        var sum = 0.0
        for v in samples { sum += Double(v) * Double(v) }
        return sum / Double(samples.count)
    }

    static func silence(seconds: Double) -> [Float] { [Float](repeating: 0, count: Int(seconds * Double(NBTV.sampleRate))) }

    /// 模擬 SSB 電台收進來的音訊：加白雜訊、整個頻譜平移（電台沒對準頻率）、過電台的通帶（約 250–2750 Hz）。
    /// - signalPower: 訊號在發射期間的平均功率，用來換算雜訊；snrDb 是 3 kHz 雜訊頻寬的訊雜比。snrDb 為 nil 時不加雜訊。
    /// - noiseOnlyLevelDb: 沒有訊號時（signalPower 為 0）雜訊過通帶後的音量。
    /// - outputLevelDb: 不是 nil 時，把訊號期間的音量調到這個值（dBFS）。
    static func radioChannel(_ input: [Float], signalPower: Double, snrDb: Double?, shiftHz: Double, noiseOnlyLevelDb: Double = -32,
                             outputLevelDb: Double? = nil, seed: UInt64 = 2026) -> [Float] {
        let count = input.count
        let rate = Double(NBTV.sampleRate)
        var log2n = vDSP_Length(1)
        while (1 << log2n) < count { log2n += 1 }
        let size = 1 << log2n
        var real = [Float](repeating: 0, count: size)
        var imag = [Float](repeating: 0, count: size)
        real.replaceSubrange(0..<count, with: input)

        // 白雜訊：48 kHz 取樣下功率 σ² 分布在 0–24 kHz，3 kHz 內的雜訊功率是 σ²/8
        var rng = Random(seed: seed)
        var sigma = 0.0
        if signalPower > 0, let snrDb {
            sigma = (8 * signalPower / pow(10, snrDb / 10)).squareRoot()
        } else if signalPower <= 0 {
            // 只有雜訊：通帶寬約 2.5 kHz，佔 24 kHz 的 2.5/24
            sigma = pow(10, noiseOnlyLevelDb / 20) / (2.5 / 24.0).squareRoot()
        }
        if sigma > 0 {
            for i in 0..<count { real[i] += Float(sigma * rng.gauss()) }
        }

        guard let setup = vDSP_create_fftsetup(log2n, FFTRadix(kFFTRadix2)) else { return input }
        defer { vDSP_destroy_fftsetup(setup) }
        real.withUnsafeMutableBufferPointer { re in
            imag.withUnsafeMutableBufferPointer { im in
                var split = DSPSplitComplex(realp: re.baseAddress!, imagp: im.baseAddress!)
                vDSP_fft_zip(setup, &split, 1, log2n, FFTDirection(kFFTDirection_Forward))

                // 正頻率的每一格往上搬 shift 格（等於整個頻譜平移），再乘上通帶的形狀；負頻率取共軛對稱
                let binHz = rate / Double(size)
                let shift = Int((shiftHz / binHz).rounded())
                let half = size / 2
                var outRe = [Float](repeating: 0, count: half + 1)
                var outIm = [Float](repeating: 0, count: half + 1)
                for k in 1..<half {
                    let source = k - shift
                    guard source >= 1, source < half else { continue }
                    let hz = Double(k) * binHz
                    // 通帶 250–2750 Hz，兩邊各 100 Hz 的餘弦過渡帶；通帶外留一點點（−50 dB），像真的濾波器
                    var gain = 0.003
                    if hz >= 300, hz <= 2700 {
                        gain = 1
                    } else if hz > 200, hz < 300 {
                        gain = max(gain, 0.5 - 0.5 * cos(.pi * (hz - 200) / 100))
                    } else if hz > 2700, hz < 2800 {
                        gain = max(gain, 0.5 + 0.5 * cos(.pi * (hz - 2700) / 100))
                    }
                    outRe[k] = re[source] * Float(gain)
                    outIm[k] = im[source] * Float(gain)
                }
                for k in 0..<size {
                    if k == 0 || k == half {
                        re[k] = 0
                        im[k] = 0
                    } else if k < half {
                        re[k] = outRe[k]
                        im[k] = outIm[k]
                    } else {
                        re[k] = outRe[size - k]
                        im[k] = -outIm[size - k]
                    }
                }
                vDSP_fft_zip(setup, &split, 1, log2n, FFTDirection(kFFTDirection_Inverse))
            }
        }
        var gain = 1.0 / Double(size)
        if let outputLevelDb, signalPower > 0 {
            let total = signalPower + (snrDb.map { signalPower / pow(10, $0 / 10) * 2.5 / 3.0 } ?? 0)
            gain *= pow(10, outputLevelDb / 20) / total.squareRoot()
        }
        return (0..<count).map { real[$0] * Float(gain) }
    }

    /// 模擬真實短波天波傳播與 SSB 收發機失真（參考 ITU-R F.1487 與 FreeDV radae 的 ch 模擬器）：
    ///   * 發射端 Hilbert 複數包絡削波（clipDb > 0 時限制包絡峰值對均方根比，模擬功放／ALC 飽和）
    ///   * Watterson 雙路徑瑞利衰落（高斯形都卜勒頻譜，兩路各佔一半功率；預設為 MPP：2 ms 延遲、1 Hz 都卜勒擴散）
    ///   * 頻率偏移與線性頻率漂移 df/dt（電台溫漂或電離層都卜勒變化）
    ///   * 以 3 kHz 雜訊頻寬計的高斯白雜訊，以及隨機間隔的脈衝雜訊叢發（雷電天電／切換突波）
    ///   * 接收端 SSB 帶通濾波器（預設 300–2600 Hz，兩側各 100 Hz 餘弦過渡帶）
    struct HfChannelSpec {
        var delayMs: Double = 2.0
        var dopplerHz: Double = 1.0
        var snrDb: Double? = 12.0
        var offsetHz: Double = 0.0
        var driftHzPerSec: Double = 0.0
        var clipDb: Double = 0.0
        var impulseRate: Double = 0.0
        var impulseDb: Double = 18.0
        var impulseMs: Double = 15.0
        var passbandLowHz: Double = 300.0
        var passbandHighHz: Double = 2600.0
        var outputLevelDb: Double? = -18.0
        var seed: UInt64 = 2026

        static func mpg(snrDb: Double? = 14.0) -> Self { Self(delayMs: 0.5, dopplerHz: 0.1, snrDb: snrDb) }
        static func mpp(snrDb: Double? = 12.0) -> Self { Self(delayMs: 2.0, dopplerHz: 1.0, snrDb: snrDb) }
        static func mppa(snrDb: Double? = 13.0) -> Self { Self(delayMs: 3.0, dopplerHz: 1.0, snrDb: snrDb) }
        static func mpd(snrDb: Double? = 14.0) -> Self { Self(delayMs: 4.0, dopplerHz: 2.0, snrDb: snrDb) }
    }

    static func hfChannel(_ input: [Float], signalPower: Double, spec: HfChannelSpec = HfChannelSpec()) -> [Float] {
        let count = input.count
        guard count > 0 else { return [] }
        let rate = Double(NBTV.sampleRate)
        var log2n = vDSP_Length(1)
        while (1 << log2n) < count { log2n += 1 }
        let size = 1 << log2n
        let half = size / 2
        guard let setup = vDSP_create_fftsetup(log2n, FFTRadix(kFFTRadix2)) else { return input }
        defer { vDSP_destroy_fftsetup(setup) }

        // 1. 以 FFT 求解析訊號 z[n] = x[n] + j·H{x[n]}
        var real = [Float](repeating: 0, count: size)
        var imag = [Float](repeating: 0, count: size)
        real.replaceSubrange(0..<count, with: input)
        real.withUnsafeMutableBufferPointer { re in
            imag.withUnsafeMutableBufferPointer { im in
                var split = DSPSplitComplex(realp: re.baseAddress!, imagp: im.baseAddress!)
                vDSP_fft_zip(setup, &split, 1, log2n, FFTDirection(kFFTDirection_Forward))
                re[0] = 0; im[0] = 0; re[half] = 0; im[half] = 0
                let scale = Float(2.0 / Double(size))
                for k in 1..<half {
                    re[k] *= scale
                    im[k] *= scale
                }
                for k in (half + 1)..<size {
                    re[k] = 0
                    im[k] = 0
                }
                vDSP_fft_zip(setup, &split, 1, log2n, FFTDirection(kFFTDirection_Inverse))
            }
        }
        var anaRe = Array(real.prefix(count))
        var anaIm = Array(imag.prefix(count))
        if spec.clipDb > 0, signalPower > 0 {
            let limit = Float((2.0 * signalPower).squareRoot() * pow(10.0, spec.clipDb / 20.0))
            for i in 0..<count {
                let mag = hypot(anaRe[i], anaIm[i])
                if mag > limit {
                    let s = limit / mag
                    anaRe[i] *= s
                    anaIm[i] *= s
                }
            }
        }

        // 2. Watterson 高斯都卜勒雙路徑瑞利衰落（每 10 ms 更新一次增益，中間線性內插）
        var rng = Random(seed: spec.seed)
        func cgauss() -> (Double, Double) {
            let r = rng.gauss()
            let m = rng.gauss()
            let invSqrt2 = 0.70710678118654752440
            return (r * invSqrt2, m * invSqrt2)
        }
        struct Fader {
            var taps: [Double] = []
            var histRe: [Double] = []
            var histIm: [Double] = []
            var pos = 0
            var curRe = 1.0, curIm = 0.0
            var nextRe = 1.0, nextIm = 0.0
            func filter() -> (Double, Double) {
                var ar = 0.0, ai = 0.0
                var idx = pos
                let n = histRe.count
                for t in taps {
                    ar += t * histRe[idx]
                    ai += t * histIm[idx]
                    idx += 1
                    if idx == n { idx = 0 }
                }
                return (ar, ai)
            }
        }
        let fading = spec.dopplerHz > 0
        let delay = (fading && spec.delayMs > 0) ? Int((spec.delayMs * 1e-3 * rate).rounded()) : 0
        let paths = delay > 0 ? 2 : 1
        let fadeInterval = NBTV.sampleRate / 100
        var faders = [Fader(), Fader()]
        if fading {
            let fadeRate = rate / Double(fadeInterval)
            let sigma = max(spec.dopplerHz, 0.01) / 2.0
            let sigmaT = 1.0 / (2.0 * 2.0.squareRoot() * .pi * sigma)
            let halfTaps = min(2000, Int(ceil(4.5 * sigmaT * fadeRate)))
            let pathPower = 1.0 / Double(paths)
            for p in 0..<paths {
                var energy = 0.0
                for n in -halfTaps...halfTaps {
                    let u = 2.0 * .pi * sigma * (Double(n) / fadeRate)
                    let v = exp(-u * u)
                    faders[p].taps.append(v)
                    energy += v * v
                }
                let scale = (pathPower / energy).squareRoot()
                for k in faders[p].taps.indices { faders[p].taps[k] *= scale }
                let len = faders[p].taps.count
                faders[p].histRe = [Double](repeating: 0, count: len)
                faders[p].histIm = [Double](repeating: 0, count: len)
                for k in 0..<len {
                    let g = cgauss()
                    faders[p].histRe[k] = g.0
                    faders[p].histIm[k] = g.1
                }
                let c0 = faders[p].filter()
                faders[p].curRe = c0.0; faders[p].curIm = c0.1
                let gNext = cgauss()
                faders[p].histRe[faders[p].pos] = gNext.0
                faders[p].histIm[faders[p].pos] = gNext.1
                faders[p].pos = (faders[p].pos + 1) % len
                let c1 = faders[p].filter()
                faders[p].nextRe = c1.0; faders[p].nextIm = c1.1
            }
        }

        // 3. 逐取樣合成多路徑、頻偏與線性漂移，再疊加白雜訊與脈衝雜訊叢發
        let noiseSigma = (signalPower > 0 && spec.snrDb != nil) ? (8.0 * signalPower / pow(10.0, spec.snrDb! / 10.0)).squareRoot() : 0.0
        let impulseSigma = (signalPower > 0 && spec.impulseRate > 0) ? (signalPower * pow(10.0, spec.impulseDb / 10.0)).squareRoot() : 0.0
        let impulseLen = max(1, Int((spec.impulseMs * 1e-3 * rate).rounded()))
        var fadePhase = 0, impulseLeft = 0
        var phase = 0.0, instHz = spec.offsetHz
        for i in 0..<size { real[i] = 0; imag[i] = 0 }
        for i in 0..<count {
            var zr = Double(anaRe[i]), zi = Double(anaIm[i])
            if fading {
                let frac = Double(fadePhase) / Double(fadeInterval)
                let g0r = faders[0].curRe + (faders[0].nextRe - faders[0].curRe) * frac
                let g0i = faders[0].curIm + (faders[0].nextIm - faders[0].curIm) * frac
                var fr = g0r * zr - g0i * zi
                var fi = g0r * zi + g0i * zr
                if paths == 2, i >= delay {
                    let dr = Double(anaRe[i - delay]), di = Double(anaIm[i - delay])
                    let g1r = faders[1].curRe + (faders[1].nextRe - faders[1].curRe) * frac
                    let g1i = faders[1].curIm + (faders[1].nextIm - faders[1].curIm) * frac
                    fr += g1r * dr - g1i * di
                    fi += g1r * di + g1i * dr
                }
                zr = fr; zi = fi
                fadePhase += 1
                if fadePhase == fadeInterval {
                    fadePhase = 0
                    for p in 0..<paths {
                        faders[p].curRe = faders[p].nextRe
                        faders[p].curIm = faders[p].nextIm
                        let g = cgauss()
                        faders[p].histRe[faders[p].pos] = g.0
                        faders[p].histIm[faders[p].pos] = g.1
                        faders[p].pos = (faders[p].pos + 1) % faders[p].histRe.count
                        let nxt = faders[p].filter()
                        faders[p].nextRe = nxt.0
                        faders[p].nextIm = nxt.1
                    }
                }
            }
            if spec.offsetHz != 0 || spec.driftHzPerSec != 0 {
                let c = cos(phase), s = sin(phase)
                let rr = zr * c - zi * s
                let ri = zr * s + zi * c
                zr = rr; zi = ri
                phase += 2.0 * .pi * instHz / rate
                instHz += spec.driftHzPerSec / rate
                if phase > .pi { phase -= 2.0 * .pi }
                else if phase < -.pi { phase += 2.0 * .pi }
            }
            var y = zr
            if noiseSigma > 0 { y += noiseSigma * rng.gauss() }
            if impulseSigma > 0 {
                if impulseLeft == 0, rng.uniform() < spec.impulseRate / rate { impulseLeft = impulseLen }
                if impulseLeft > 0 {
                    impulseLeft -= 1
                    y += impulseSigma * rng.gauss()
                }
            }
            real[i] = Float(y)
        }

        // 4. SSB 收發機帶通濾波器（預設 300–2600 Hz，兩側各 100 Hz 餘弦過渡帶，通帶外 −50 dB）
        real.withUnsafeMutableBufferPointer { re in
            imag.withUnsafeMutableBufferPointer { im in
                var split = DSPSplitComplex(realp: re.baseAddress!, imagp: im.baseAddress!)
                vDSP_fft_zip(setup, &split, 1, log2n, FFTDirection(kFFTDirection_Forward))
                let binHz = rate / Double(size)
                let lo = spec.passbandLowHz, hi = spec.passbandHighHz
                re[0] = 0; im[0] = 0; re[half] = 0; im[half] = 0
                for k in 1..<half {
                    let hz = Double(k) * binHz
                    var g = 0.003
                    if hz >= lo, hz <= hi {
                        g = 1.0
                    } else if hz > lo - 100.0, hz < lo {
                        g = max(g, 0.5 - 0.5 * cos(.pi * (hz - (lo - 100.0)) / 100.0))
                    } else if hz > hi, hz < hi + 100.0 {
                        g = max(g, 0.5 + 0.5 * cos(.pi * (hz - hi) / 100.0))
                    }
                    let fg = Float(g)
                    re[k] *= fg
                    im[k] *= fg
                    re[size - k] = re[k]
                    im[size - k] = -im[k]
                }
                vDSP_fft_zip(setup, &split, 1, log2n, FFTDirection(kFFTDirection_Inverse))
            }
        }
        var gain = 1.0 / Double(size)
        if let outputLevelDb = spec.outputLevelDb, signalPower > 0 {
            let bwHz = max(100.0, spec.passbandHighHz - spec.passbandLowHz + 100.0)
            let total = signalPower + (spec.snrDb.map { signalPower / pow(10.0, $0 / 10.0) * (bwHz / 3000.0) } ?? 0)
            gain *= pow(10.0, outputLevelDb / 20.0) / total.squareRoot()
        }
        return (0..<count).map { real[$0] * Float(gain) }
    }

    /// 把一段音訊分塊餵給接收機與頻譜分析（像音訊裝置那樣一次一小段）。
    /// 回傳每一塊的更新（狀態、解出來的幀、頻譜列），順序與實際接收時相同。
    static func receive(_ audio: [Float], receiver: CoreReceiver = CoreReceiver(), spectrum: CoreSpectrum = CoreSpectrum()) -> [RxUpdate] {
        var updates: [RxUpdate] = []
        let chunk = NBTV.sampleRate / 50
        var position = 0
        while position < audio.count {
            let end = min(position + chunk, audio.count)
            let block = Array(audio[position..<end])
            receiver.push(block)
            spectrum.push(block)
            var update = RxUpdate()
            update.take(receiver.status())
            while let frame = receiver.pollFrame() { update.frames.append(frame) }
            while let row = spectrum.poll() { update.spectrumRows.append(row) }
            updates.append(update)
            position = end
        }
        return updates
    }

    /// 把一段送出去的音訊交給頻譜分析（發射監看），回傳頻譜列。
    static func monitorRows(_ audio: [Float]) -> [[Float]] {
        let spectrum = CoreSpectrum()
        var rows: [[Float]] = []
        let chunk = NBTV.sampleRate / 20
        var position = 0
        while position < audio.count {
            let end = min(position + chunk, audio.count)
            spectrum.push(Array(audio[position..<end]))
            while let row = spectrum.poll() { rows.append(row) }
            position = end
        }
        return rows
    }

    /// 用一張圖做一段示範影片（H.264、1920×1080）：畫面慢慢往上移，每一格都不一樣。
    /// transform：寫進影片軌的顯示方向（手機直拍的影片就是靠它記錄要轉 90 度）。
    static func makeVideo(at url: URL, from image: CGImage, seconds: Int = 38, fps: Int32 = 5, transform: CGAffineTransform? = nil) -> Bool {
        let width = 1920, height = 1080
        try? FileManager.default.removeItem(at: url)
        guard let writer = try? AVAssetWriter(outputURL: url, fileType: .mp4) else { return false }
        let input = AVAssetWriterInput(mediaType: .video, outputSettings: [
            AVVideoCodecKey: AVVideoCodecType.h264, AVVideoWidthKey: width, AVVideoHeightKey: height,
        ])
        input.expectsMediaDataInRealTime = false
        if let transform { input.transform = transform }
        let adaptor = AVAssetWriterInputPixelBufferAdaptor(assetWriterInput: input, sourcePixelBufferAttributes: [
            kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_32BGRA,
            kCVPixelBufferWidthKey as String: width, kCVPixelBufferHeightKey as String: height,
        ])
        guard writer.canAdd(input) else { return false }
        writer.add(input)
        guard writer.startWriting() else { return false }
        writer.startSession(atSourceTime: .zero)
        let total = seconds * Int(fps)
        guard let space = CGColorSpace(name: CGColorSpace.sRGB) else { return false }
        for index in 0..<total {
            var waited = 0
            while !input.isReadyForMoreMediaData, waited < 5000 {
                usleep(1000)
                waited += 1
            }
            guard let pool = adaptor.pixelBufferPool else { return false }
            var buffer: CVPixelBuffer?
            CVPixelBufferPoolCreatePixelBuffer(nil, pool, &buffer)
            guard let buffer else { return false }
            CVPixelBufferLockBaseAddress(buffer, [])
            if let context = CGContext(data: CVPixelBufferGetBaseAddress(buffer), width: width, height: height, bitsPerComponent: 8,
                                       bytesPerRow: CVPixelBufferGetBytesPerRow(buffer), space: space,
                                       bitmapInfo: CGImageAlphaInfo.premultipliedFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue) {
                // 4:3 的圖放大到蓋滿 16:9，多出來的高度用來上下移動
                let scaledHeight = CGFloat(width) * CGFloat(image.height) / CGFloat(image.width)
                let travel = scaledHeight - CGFloat(height)
                let offset = -travel * CGFloat(index) / CGFloat(max(total - 1, 1))
                context.interpolationQuality = .none
                context.draw(image, in: CGRect(x: 0, y: offset, width: CGFloat(width), height: scaledHeight))
            }
            CVPixelBufferUnlockBaseAddress(buffer, [])
            if !adaptor.append(buffer, withPresentationTime: CMTime(value: CMTimeValue(index), timescale: fps)) { return false }
        }
        input.markAsFinished()
        let done = DispatchSemaphore(value: 0)
        writer.finishWriting { done.signal() }
        done.wait()
        return writer.status == .completed
    }

    /// 把一張圖存成圖片檔，類型照副檔名（png、jpg、tiff、heic…）；這台電腦寫不出那種類型時回傳 false。
    /// scale：先放大幾倍（不內插，一個像素變成一格）。orientation：寫進檔案的顯示方向（EXIF 的 1–8；
    /// 手機直拍的相片是 6：存的像素是橫的，看的時候要順時針轉 90 度）。
    @discardableResult
    static func writeImage(_ image: CGImage, to url: URL, scale: Int = 1, orientation: Int? = nil) -> Bool {
        var output = image
        if scale > 1, let space = CGColorSpace(name: CGColorSpace.sRGB),
           let context = CGContext(data: nil, width: image.width * scale, height: image.height * scale, bitsPerComponent: 8, bytesPerRow: 0,
                                   space: space, bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue) {
            context.interpolationQuality = .none
            context.draw(image, in: CGRect(x: 0, y: 0, width: image.width * scale, height: image.height * scale))
            output = context.makeImage() ?? image
        }
        let type = UTType(filenameExtension: url.pathExtension) ?? .png
        try? FileManager.default.removeItem(at: url)
        guard let destination = CGImageDestinationCreateWithURL(url as CFURL, type.identifier as CFString, 1, nil) else { return false }
        var properties: [CFString: Any] = [kCGImageDestinationLossyCompressionQuality: 0.95]
        if let orientation { properties[kCGImagePropertyOrientation] = orientation }
        CGImageDestinationAddImage(destination, output, properties as CFDictionary)
        return CGImageDestinationFinalize(destination)
    }

    /// 讓主執行緒的事件迴圈跑一下（等非同步的回呼、讓 SwiftUI 排版）。
    static func spin(_ seconds: Double) {
        RunLoop.main.run(until: Date().addingTimeInterval(seconds))
    }

    /// 邊跑事件迴圈邊等條件成立，最多等 timeout 秒。
    static func wait(timeout: Double, until condition: () -> Bool) -> Bool {
        let deadline = Date().addingTimeInterval(timeout)
        while !condition() {
            if Date() > deadline { return false }
            spin(0.02)
        }
        return true
    }
}
