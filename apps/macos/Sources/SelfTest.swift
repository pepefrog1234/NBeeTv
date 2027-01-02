// 開發用，都不開視窗：
//   --transmit-test／--receive-test：把測試圖送到某個輸出裝置／從某個輸入裝置接收（見各函式的說明）
//   --selftest [--rig 主機:連接埠] [--no-camera] [--no-audio] [--no-devices]：逐項檢查外殼自己的零件
//   （--no-camera 不開鏡頭，--no-audio 不經過音訊裝置，--no-devices 兩者都不要；
//     --ask-camera 還沒有相機權限時向系統要求，--save-camera-frame <檔名> 把鏡頭取到的那一格存成 PPM）：
//   1. Swift 與核心之間的收發（不經音訊裝置），包含送全黑、全白的畫面
//   2. 影片檔來源（做一段影片、開啟、跳到指定位置、取一格），以及用影片當來源的整個發射流程
//      （音訊輸出換成模擬的、PTT 換成記錄用的：按下發射自動播放，播完自動停止、放開 PTT），
//      以及定時發射（另外把時鐘換成假的：到了時間自動發射、該跳過的時候跳過、超過上限自動停止）
//      把一段收到的畫面存成影片（讀回來檢查格式與每一格；勾了的話每一張的左上角印著它的訊雜比）、
//      畫布（印在送出畫面上的字，含經過整個發射流程）、
//      圖片序列（挑圖片檔與排序、照記載的方向轉正，以及用它當來源的整個發射流程：依序送、送完自動停止、沒送出去的下次再送）
//   3. rigctld 的 PTT（要給 --rig，對著真的 rigctld 測）；用 CAT 指令的 PTT 用 Hamlib 不接電台的示範機測
//      （自己開的 rigctld，只聽本機的臨時連接埠，不碰任何序列埠；這台電腦沒有裝 Hamlib 就略過）
//   4. 音訊輸出（需要 BlackHole 虛擬音效卡）
//   5. 經 BlackHole 自發自收（另外需要麥克風權限）
import AppKit
import AVFoundation
import CNBTV
import Combine
import Foundation
import SwiftUI

enum SelfTest {
    private static var failures = 0

    private static func report(_ name: String, _ ok: Bool?, _ detail: String = "") {
        let mark = ok == nil ? "略過" : (ok == true ? "通過" : "失敗")
        print("[selftest] \(name)：\(mark)\(detail.isEmpty ? "" : "　\(detail)")")
        if ok == false { failures += 1 }
    }

    private static func option(_ name: String, in arguments: [String]) -> String? {
        guard let index = arguments.firstIndex(of: name), index + 1 < arguments.count else { return nil }
        return arguments[index + 1]
    }

    /// --transmit-test --device <名稱> [--mode <編號>] [--frames <張數>] [--groups <每張組數>] [--callsign <呼號>] [--flat <0–255>]
    /// 不開視窗，把內附的測試圖用指定的模式送到指定的輸出裝置（配合另一個行程或真的 app 的接收測試）。
    /// --flat 改送整張同一個亮度的畫面（很暗、過曝或被蓋住的鏡頭拍到的就是這種畫面）。
    static func transmitTest(arguments: [String]) -> Int32 {
        NSApplication.shared.setActivationPolicy(.prohibited)
        setvbuf(stdout, nil, _IOLBF, 0)
        L10n.use(L10n.source)
        let name = option("--device", in: arguments) ?? "BlackHole"
        guard let device = AudioDevices.outputs().first(where: { $0.name.contains(name) }) else {
            print("[transmit-test] 找不到輸出裝置「\(name)」")
            return 1
        }
        let modeID = option("--mode", in: arguments).flatMap(Int.init) ?? Modes.defaultID
        let count = option("--frames", in: arguments).flatMap(Int.init) ?? 3
        guard let mode = Modes.find(modeID) else { return 1 }
        // 畫面的大小跟著模式：測試圖是 96×72，畫面比較大的模式（15）每個像素重複放大
        var images = ["coffee", "rocket", "cat"].compactMap(Demo.testImage).compactMap { Demo.enlarge($0, to: mode.pictureSize) }
        if let level = option("--flat", in: arguments).flatMap({ UInt8($0) }) {
            images = [Data(repeating: level, count: mode.pictureSize.rgbBytes)]
        }
        guard !images.isEmpty else { return 1 }
        let tx = CoreTransmitter()
        tx.setMode(modeID)
        if let raw = option("--groups", in: arguments) {
            guard mode.adjustableGroups, let groups = Int(raw), tx.setHQGroups(groups) else {
                print("[transmit-test] --groups 只適用於模式 10，範圍 4–11")
                return 1
            }
        }
        tx.setCallsign(option("--callsign", in: arguments) ?? "N0CALL")
        let output = AudioOutput(queueSeconds: max(14, Double(tx.frameSamples) / Double(NBTV.sampleRate) + 2))
        do {
            try output.start(deviceID: device.id)
        } catch {
            print("[transmit-test] \(error.localizedDescription)")
            return 1
        }
        var total = output.enqueue(Demo.silence(seconds: 0.5)) ? Int(0.5 * Double(NBTV.sampleRate)) : 0
        for index in 0..<count {
            guard let frame = tx.encode(rgb: images[index % images.count]) else { return 1 }
            // 佇列快空了才排下一張，和 app 的做法一樣
            guard Demo.wait(timeout: 35, until: { output.queuedSamples < NBTV.sampleRate }),
                  output.enqueue(frame.samples) else { output.stop(); return 1 }
            total += frame.samples.count
            print("[transmit-test] 送出第 \(index + 1) 張（\(mode.label)）")
        }
        let tail = tx.finish() + Demo.silence(seconds: 0.5)
        output.enqueue(tail)
        total += tail.count
        _ = Demo.wait(timeout: 60) { output.playedSamples >= Int64(total) }
        output.stop()
        print("[transmit-test] 完成，輸出佇列中途空掉 \(max(0, output.underruns - 1)) 次")
        return 0
    }

    /// --receive-test --device <名稱> [--seconds <秒數>]
    /// 不開視窗，從指定的輸入裝置接收，印出解出來的每一幀。
    static func receiveTest(arguments: [String]) -> Int32 {
        NSApplication.shared.setActivationPolicy(.prohibited)
        setvbuf(stdout, nil, _IOLBF, 0)
        L10n.use(L10n.source)
        let name = option("--device", in: arguments) ?? "BlackHole"
        let seconds = option("--seconds", in: arguments).flatMap(Double.init) ?? 15
        guard let device = AudioDevices.inputs().first(where: { $0.name.contains(name) }) else {
            print("[receive-test] 找不到輸入裝置「\(name)」")
            return 1
        }
        guard AVCaptureDevice.authorizationStatus(for: .audio) == .authorized else {
            print("[receive-test] 沒有麥克風權限")
            return 1
        }
        let receiver = CoreReceiver()
        let queue = DispatchQueue(label: "nbtv.receive-test")
        var decoded = 0
        var received = 0
        var peak: Float = 0
        let input = AudioInput()
        input.onSamples = { samples in
            queue.async {
                receiver.push(samples)
                received += samples.count
                peak = max(peak, samples.map { abs($0) }.max() ?? 0)
                while let frame = receiver.pollFrame() {
                    if frame.decoded { decoded += 1 }
                    print("[receive-test] \(Modes.find(frame.modeID)?.label ?? "?")：\(frame.decoded ? "有畫面" : "沒有畫面")，呼號 \(frame.callsign)，"
                        + "第 \(frame.sequence + 1) 張，訊雜比 \(String(format: "%.1f", frame.snrDb)) dB")
                }
            }
        }
        do {
            try input.start(deviceID: device.id)
        } catch {
            print("[receive-test] \(error.localizedDescription)")
            return 1
        }
        let began = Date()
        Demo.spin(seconds)
        input.stop()
        let elapsed = Date().timeIntervalSince(began)
        let (count, total, level) = queue.sync { (decoded, received, peak) }
        // 裝置不是 48 kHz 時要轉換：交給接收機的取樣數應該是每秒 48000 個左右
        print(String(format: "[receive-test] 「%@」（裝置取樣率 %.0f Hz）：%.1f 秒收到 %d 個取樣（每秒 %.0f 個），峰值 %.3f", device.name,
                     AudioDevices.sampleRate(device.id), elapsed, total, Double(total) / elapsed, level))
        print("[receive-test] \(Int(seconds)) 秒內收到 \(count) 張")
        return 0
    }

    private static func testUpdatePolicy() {
        let files = FileManager.default
        let root = files.temporaryDirectory.appendingPathComponent("nbtv-update-test-" + UUID().uuidString)
        defer { try? files.removeItem(at: root) }
        do {
            try files.createDirectory(at: root, withIntermediateDirectories: true)
            let radio = AppModel(settings: AppSettings(store: nil), live: false)
            let idle = !radio.busyForUpdate
            radio.txPhase = .starting
            let tx = radio.busyForUpdate
            radio.txPhase = .idle
            radio.synced = true
            let rx = radio.busyForUpdate
            radio.synced = false
            radio.voiceRxSynced = true
            let voice = radio.busyForUpdate
            radio.voiceRxSynced = false
            radio.pttWarning = "PTT"
            report("更新：發射、已同步收圖或語音及待確認的 PTT 都會延後安裝", idle && tx && rx && voice && radio.busyForUpdate)
            let tag = "v0.10.0"
            let name = "NBeeTv-0.10.0-macos-" + MacRelease.arch + "-app.zip"
            let asset: [String: Any] = ["name": name, "size": 1, "state": "uploaded", "digest": "sha256:" + String(repeating: "a", count: 64),
                                        "browser_download_url": MacRelease.downloadBase + tag + "/" + name]
            func metadata(pre: Bool = false, draft: Bool = false, asset: [String: Any]) throws -> Data {
                try JSONSerialization.data(withJSONObject: ["tag_name": tag, "draft": draft, "prerelease": pre, "assets": [asset]] as [String: Any])
            }
            let stable = try metadata(asset: asset)
            let newer = try MacRelease.newer(stable, than: "0.9.9") != nil
            let same = try MacRelease.newer(stable, than: "0.10.0") == nil
            let older = try MacRelease.newer(stable, than: "1.0.0") == nil
            let pre = try MacRelease.newer(metadata(pre: true, asset: asset), than: "0.9.9") == nil
            let draft = try MacRelease.newer(metadata(draft: true, asset: asset), than: "0.9.9") == nil
            var wrongURL = asset
            wrongURL["browser_download_url"] = "https://example.com/" + name
            let refused = (try? MacRelease.newer(metadata(asset: wrongURL), than: "0.9.9")) == nil
            report("更新：正式版、版本順序、草稿、預發、來源驗證", newer && same && older && pre && draft && refused)
            let source = root.appendingPathComponent("AppTranslocation/test/d/NBTV.app")
            let apps = root.appendingPathComponent("Applications")
            try files.createDirectory(at: apps, withIntermediateDirectories: true)
            let standard = try UpdateLocation.choose(for: source, version: "0.10.0", userApps: apps)
            try Data("keep".utf8).write(to: standard.target)
            let secondary = try UpdateLocation.choose(for: source, version: "0.10.0", userApps: apps)
            let existing = try Data(contentsOf: standard.target)
            report("更新：唯讀副本另裝與同名衝突", standard.relocated && secondary.relocated &&
                   standard.target.lastPathComponent == "NBTV.app" && secondary.target.lastPathComponent == "NBeeTV.app" && existing == Data("keep".utf8))
        } catch { report("更新檢查", false, error.localizedDescription) }
    }

    static func run(arguments: [String]) -> Int32 {
        NSApplication.shared.setActivationPolicy(.prohibited)
        setvbuf(stdout, nil, _IOLBF, 0)
        // 測試裡會比對 app 產生的文字，所以固定用原始碼的語言（繁體中文），不跟著這台電腦的系統語言變；
        // 各語言的翻譯另外有一項專門檢查（testLocalization）
        L10n.use(L10n.source)
        print("[selftest] 核心 \(NBTV.version)，模式 \(Modes.all.count) 個")
        guard let coffee = Demo.testImage("coffee"), let rocket = Demo.testImage("rocket") else {
            report("內附的測試圖", false)
            return 1
        }
        // --no-camera：不開鏡頭。--no-audio：不經過音訊裝置（BlackHole 上有別的程式在收發時，自發自收的結果沒有意義，
        // 送出去的測試訊號也會混進別人的聲音裡）。--no-devices：兩者都不要。
        let devices = !arguments.contains("--no-devices")
        let useCamera = devices && !arguments.contains("--no-camera")
        let useAudio = devices && !arguments.contains("--no-audio")
        // 各模式的預設模型，以及模式 8–14 在短波分頻使用的替代權重。
        let models = Modes.all.map {
            "\($0.name)：模型 \($0.modelName)、識別碼 \(LearnedModel.idText(modeID: $0.id) ?? "?")、"
                + "\($0.learnedValues) 個實數\($0.largeModel ? "、大型網路" : "")\($0.largePicture ? "、畫面 \($0.pictureSize.text)" : "")"
        }
        var used = Set(Modes.all.map(\.modelName))
        var singles: [String] = []
        for (mode, crc) in [(8, UInt32(0x45470107)), (9, 0x0CF4BF95), (10, 0xE07E4DB5)] {
            if let single = LearnedModel.find(modeID: mode, singleGroup: true), nbtv_model_id(single.handle) == crc {
                used.insert(single.name)
                singles.append(String(format: "模式 %d 單組：%@、%08X", mode, single.name, crc))
            }
        }
        report("各模式的模型", used == Set(LearnedModel.resourceNames) && singles.count == 3,
               (models + singles).joined(separator: "；"))
        guard !Modes.all.isEmpty else {
            print("[selftest] 1 項失敗")
            return 1
        }
        // 合併最近幾幀用的權重：每一份都載入得了，而且配的是 app 裡有的模型
        let merges = zip(MergeWeights.loaded, MergeWeights.modelIDs).map { String(format: "%@（配模型 %08X）", $0.name, $1) }
        report("合併最近幾幀的權重", MergeWeights.loaded.count == MergeWeights.resourceNames.count
                   && MergeWeights.modelIDs.allSatisfy { LearnedModel.ids.contains($0) },
               merges.isEmpty ? "app 裡沒有" : merges.joined(separator: "；"))
        // 開發用：--only <關鍵字> 只跑下面這一串裡關鍵字相符的幾項（改了某一塊，不必每次等全部跑完）
        let only = option("--only", in: arguments)
        func run(_ key: String, _ test: () -> Void) {
            if only == nil || key.contains(only ?? "") { test() }
        }
        run("update") { testUpdatePolicy() }
        run("ux-transition") { testTransitionAndUXFeatures(coffee) }
        run("core") { testCoreLoopback(coffee) }
        run("channel") { testHfChannel(coffee, rocket) }
        run("hq10") { testHQ(coffee, rocket, modeID: 10) }
        run("hq9") { testHQ(coffee, rocket, modeID: 9) }
        run("hq8") { testHQ(coffee, rocket, modeID: 8) }
        run("rx-family") { testReceiveFamily(coffee) }
        run("rx-mcp") { testReceiveMCP(coffee) }
        run("rx-mcp-http") { testReceiveMCPHTTP() }
        run("rx-mcp-claude") { testClaudeEndpoint() }
        run("rx-mcp-fixed") { testClaudeFixedRoute() }
        run("rx-mcp-guide") { testAISetupGuide() }
        run("rx-muse") {
            do { report("Muse", true, try MuseSelfTest.run(coffee)) }
            catch { report("Muse", false, String(describing: error)) }
        }
        run("mode-menu") { testModeMenu(snapshots: option("--menu-snapshots", in: arguments)) }
        run("window-resize") { testWindowResize(coffee) }
        run("fm") { testLargePicture(coffee, rocket) }
        run("fm-pilotfree") { testPilotFree(coffee) }
        run("fm-fast") { testFastFM(coffee, rocket) }
        run("merge") { testMergeFrames(coffee) }
        run("flat") { testFlatPictures() }
        run("export") { testExport(coffee) }
        run("tail") { testDroppedFrameTail(coffee, rocket) }
        run("resampler") { testResampler(coffee) }
        run("videofile") { testVideoFile(rocket) }
        run("history") { testReceivedHistory(coffee) }
        run("sequence") { testSequenceVideo(coffee, rocket) }
        run("sequence-selection") { testVideoSelection(coffee, rocket) }
        run("sequence-stamp") { testVideoStamp(coffee, rocket) }
        run("contact-tag") { testContactTags(rocket) }
        run("videotransmit") { testVideoTransmit(rocket) }
        run("images") { testImageFiles(coffee) }
        run("images-transmit") { testImageTransmit([coffee, rocket, Demo.testImage("cat") ?? coffee, colorBars()]) }
        run("images-fm") { testLargeImageSequence([coffee, rocket]) }
        run("canvas") { testCanvas(coffee) }
        run("canvas-onair") { testCanvasOnAir(rocket) }
        run("schedule") { testScheduleTimes() }
        run("schedule-transmit") { testScheduledTransmit(rocket) }
        run("safety") { testTransmitSafety(rocket) }
        run("extreme-images") { testExtremeImages([coffee, rocket, Demo.testImage("cat") ?? coffee, colorBars()]) }
        run("extreme-video") { testExtremeVideo(rocket) }
        run("extreme-recordings") { testExtremeRecordings(coffee, rocket) }
        run("cat-pulse") { testCATPulse() }
        run("cat-session") { testCATSession() }
        run("cat-read-before-ptt") { testCATReadBeforePTT() }
        run("cat-control") { testCATControl() }
        run("reporter") { testReporter() }
        run("reporter-cat") { testAutomaticReporterCAT() }
        run("hamdv") { testHamDV() }
        run("hamdv-cat") { testAutomaticReporterCAT(hamDV: true) }
        run("hamdv-spots") { testHamDVSpots() }
        run("hamdv-spots-cat") { testSpotTuning(.hamDV) }
        run("reporter-spots") { testSpotTuning(.nbeeTV) }
        run("reporter-spots-rx") { testSpotIndicators() }
        run("voice-picture") { testVoice(rocket) }
        run("voice-auto") { testAutomaticVoice() }
        run("voice-nora") { testNoraVoice() }
        run("voice-nora-split") { testNoraSplit(rocket) }
        run("voice-nora-split-pause") { testPicturePause(rocket, modeID: 14, nora: true) }
        run("voice-toggle") { testVoiceToggle() }
        run("picture-pause") { testPicturePause(rocket, modeID: 14) }
        run("picture-pause-hq") { testPicturePause(rocket, modeID: 10) }
        run("picture-pause-legacy") { testPicturePause(rocket, modeID: 14, standard: false) }
        // 一般自測涵蓋短幀與多組 HQ。--only picture-pause 會把其餘短波模式也跑過一遍。
        if only != nil {
            for modeID in [8, 9, 11, 12, 13] {
                run("picture-pause-\(modeID)") { testPicturePause(rocket, modeID: modeID) }
            }
        }
        run("voice-tuning") { testVoiceTuning() }
        run("voice-speaker") { testVoiceSpeaker() }
        run("voice-only") { testVoiceOnly(rocket) }
        run("split-preferences") { testSplitPreferences() }
        run("stored-level") { testStoredLevel() }
        run("setup-network-ptt") { testSetupNetworkPTT() }
        run("setup-icom") { testIcomSetupPreferences() }
        for modeID in 8...14 {
            run("voice-hf-split\(modeID)") { testVoice(rocket, modeID: modeID, split: true, simulateHF: arguments.contains("--hf-channel")) }
        }
        run("movie-audio") { testMovieAudio(rocket, layout: .hfSplitV2) }
        run("movie-audio-boundary") { testMovieAudioBoundary() }
        run("movie-level") { testMovieVoiceLevel() }
        run("voice-source") { testVoiceSourceSwitch() }
        run("recordings") { testRecordings(coffee, rocket) }
        run("recordings-real") { testRealRecordings() }
        run("l10n") { testLocalization() }
        if only != nil {
            run("serial") { testSerialErrors() }
            run("hamlib") { testHamlib() }
            print("[selftest] （只跑了「\(only ?? "")」相符的項目）\(failures == 0 ? "沒有失敗的項目" : "\(failures) 項失敗")")
            return failures == 0 ? 0 : 1
        }
        if useCamera {
            testCamera(ask: arguments.contains("--ask-camera"), savePath: option("--save-camera-frame", in: arguments))
        } else {
            report("鏡頭", nil, "指定了不開鏡頭")
        }
        testSerialErrors()
        testHamlib()
        if let index = arguments.firstIndex(of: "--rig"), index + 1 < arguments.count {
            testRigctld(arguments[index + 1])
        } else {
            report("rigctld PTT", nil, "沒有給 --rig 主機:連接埠")
        }
        if useAudio {
            testAudio(coffee)
        } else {
            report("音訊輸出、BlackHole 自發自收", nil, "指定了不經過音訊裝置")
        }
        if DebugTap.isEnabled, devices { testDebugTap() }
        print("[selftest] \(failures == 0 ? "沒有失敗的項目" : "\(failures) 項失敗")")
        return failures == 0 ? 0 : 1
    }

    // MARK: 1. 核心

    private static func testHQ(_ firstImage: Data, _ secondImage: Data, modeID: Int) {
        let name = "短波 HQ 模式 \(modeID)"
        let expectedSize = modeID == 8 ? PictureSize(width: 192, height: 144) : PictureSize(width: 288, height: 216)
        guard let mode = Modes.find(modeID), mode.pictureSize == expectedSize,
              let firstRGB = Demo.enlarge(firstImage, to: mode.pictureSize),
              let secondRGB = Demo.enlarge(secondImage, to: mode.pictureSize) else {
            report(name, false, "欠缺 \(expectedSize.text) 的模式或測試圖")
            return
        }
        let fixed = modeID != 10
        let groups = modeID == 8 ? 2 : 4
        let tx = CoreTransmitter()
        tx.setCallsign("N0CALL")
        guard tx.setMode(mode.id), tx.setHQGroups(fixed ? 11 : 4), !tx.setHQGroups(3), !tx.setHQGroups(12),
              let first = tx.encode(rgb: firstRGB), let second = tx.encode(rgb: secondRGB) else {
            report(name, false, "\(groups) 組的兩張圖片無法編碼")
            return
        }
        let expectedSeconds = modeID == 8 ? 5.44 : modeID == 9 ? 10.0 : 10.88
        let expectedModel = modeID == 8 ? "261201-1" : modeID == 9 ? "261201-2" : "261201-3"
        let samples = Int((expectedSeconds * Double(NBTV.sampleRate)).rounded())
        let tail = tx.finish()
        let audio = Demo.silence(seconds: 0.3) + first.samples + second.samples + tail + Demo.silence(seconds: 0.5)
        let frames = Demo.receive(audio).flatMap(\.frames)
        let model = AppModel(settings: AppSettings(store: nil), live: false)
        let start = Date()
        var ok = frames.count == 2 * groups && mode.progressive && mode.adjustableGroups == !fixed && mode.receiveFamily == .shortwave
            && mode.modelName == expectedModel && VoiceLayout.hfSplitV2.supports(mode) && !VoiceLayout.standard.supports(mode)
            && first.samples.count == samples && second.samples.count == samples && abs(mode.pictureSeconds(groups: 4) - expectedSeconds) < 0.00001
        if modeID == 9 {
            let exact = tx.frameSamples == samples && tail.isEmpty
            report("模式 9 的 48 kHz 音訊與收尾", exact, "單送 \(first.samples.count) + \(tail.count) 個取樣")
            let id = LearnedModel.id(modeID: mode.id)
            ok = ok && id == 0xB5481D19 && mode.pictureSeconds(groups: 11) == 10 && mode.secondsText(groups: 11) == mode.secondsText(groups: 4)
                && mode.summary.contains("分四組") && mode.frameSeconds == 2.48 && Modes.menuOrder.contains(where: { $0.id == modeID })
        } else if modeID == 8 {
            let id = LearnedModel.id(modeID: mode.id)
            ok = ok && id == 0xBC85E816 && abs(mode.pictureSeconds(groups: 11) - 5.44) < 0.00001 && mode.secondsText(groups: 11) == mode.secondsText(groups: 4)
                && mode.frameSeconds == 2.72 && Modes.menuOrder.contains(where: { $0.id == modeID })
        } else {
            let id = LearnedModel.id(modeID: mode.id)
            ok = ok && id == 0x7E69D57F && abs(mode.pictureSeconds(groups: 11) - 29.92) < 0.00001
        }
        for (i, frame) in frames.enumerated() {
            model.add(frame, time: start.addingTimeInterval(Double(i / groups) * expectedSeconds + Double(i % groups) * mode.frameSeconds))
            ok = ok && frame.modeID == modeID && frame.decoded && frame.headerOK && frame.callsign == "N0CALL"
                && frame.hqGroups == groups && frame.hqReceived == i % groups + 1 && frame.sequence == (i / groups) * 16 + i % groups
                && model.history.count == i / groups + 1 && model.displayedFrame?.hqReceived == frame.hqReceived
            if i % groups == groups - 1 { ok = ok && difference(frame.rgb ?? Data(), i < groups ? first.preview : second.preview) < 3 }
        }
        report(name, ok, "每張 \(first.samples.count) 個取樣，收到 \(frames.count)/\(2 * groups) 組，歷史共有 \(model.history.count)/2 張")
    }

    private static func testWindowResize(_ rgb: Data) {
        testWindowResize(rgb, layout: .hfSplitV2)
        if Voice.available { testWindowResize(rgb, layout: .hfSplitNoraV2) }
    }

    private static func testWindowResize(_ rgb: Data, layout: VoiceLayout) {
        let name = "主視窗：影片與語音控制項展開時縮小再放大" + (layout.splitNora ? "（NORA V2）" : "")
        guard let picture = NBTV.image(fromRGB: rgb),
              let url = Bundle.main.url(forResource: "voice-track", withExtension: "mp4") else {
            return report(name, false, "缺少測試圖或影片")
        }
        let settings = AppSettings(store: nil)
        settings.sourceKind = .video
        settings.txModeID = 13
        settings.voiceEnabled = true
        settings.voiceSource = .video
        settings.voiceLayout = layout
        settings.reporterEnabled = true
        let model = AppModel(settings: settings, live: false)
        defer { model.shutdown() }
        var opened: Bool?
        model.openVideo(url, autoplay: false) { opened = $0 }
        guard Demo.wait(timeout: 5, until: { opened != nil }), opened == true else {
            return report(name, false, "無法載入影片控制項")
        }
        if Voice.available && model.compatiblePictureVoiceLayout() != layout {
            return report(name, false, "影片搭配的語音模式與設定不符")
        }
        model.history = (0..<5).map {
            AppModel.ReceivedFrame(image: picture, modeID: 13, callsign: "N0CALL", sequence: $0, time: Date(), snrDb: 5)
        }
        let controller = NSHostingController(rootView: MainWindowView().environmentObject(model))
        let host = controller.view
        let window = NSWindow(contentRect: host.frame, styleMask: .borderless, backing: .buffered, defer: false)
        window.contentView = host
        defer { window.contentView = nil }
        // 若中欄或側欄把視窗撐高，SwiftUI 會把超出的內容置中，頂列和底列便會同時被裁切。
        for (width, height) in [(1280, 957), (1280, 820), (1100, 820), (1280, 957)] {
            let proposed = CGSize(width: width, height: height)
            let actual = controller.sizeThatFits(in: proposed)
            guard actual == proposed else {
                return report(name, false, "視窗可用 \(width)×\(height) pt，實際版面需要 \(actual)")
            }
            window.setContentSize(proposed)
            guard Voice.available else { continue }
            let needsScroll = height == 820
            var sidebarSize = "找不到捲動區"
            let settled = Demo.wait(timeout: 2) {
                host.layoutSubtreeIfNeeded()
                let inSidebar = CGPoint(x: host.bounds.maxX - 32, y: host.bounds.midY)
                guard let scroll = findScrollView(in: host, matching: { host.convert($0.bounds, from: $0).contains(inSidebar) }),
                      let document = scroll.documentView else { return false }
                sidebarSize = "內容 \(document.bounds.height) pt，可見 \(scroll.documentVisibleRect.height) pt"
                let distance = document.bounds.height - scroll.documentVisibleRect.height
                if !needsScroll { return abs(distance) <= 1 }
                guard distance > 1 else { return false }
                scroll.contentView.scroll(to: CGPoint(x: 0, y: distance))
                scroll.reflectScrolledClipView(scroll.contentView)
                return abs(scroll.documentVisibleRect.maxY - document.bounds.maxY) <= 1
            }
            guard settled else { return report(name, false, "\(width)×\(height) pt 側欄的可捲動範圍與內容不符（\(sidebarSize)）") }
        }
        if Voice.available {
            defer { L10n.use(L10n.source) }
            L10n.use("es")
            model.updateSpeaker(speaker: nil, output: nil, rate: 0) { _ in }
            model.apply(RxUpdate(voiceSynced: true, voiceTuning: .locked(hz: -60, corrected: true)))
            let size = CGSize(width: 1100, height: 820)
            let translated = NSHostingController(rootView: MainWindowView().environmentObject(model))
            guard model.visibleSpeakerWarning != nil, translated.sizeThatFits(in: size) == size else {
                return report(name, false, "西班牙文頻偏與喇叭警告同時顯示時無法縮至 1100×820")
            }
        }
        report(name, true, "影片、語音和兩列縮圖同時顯示，1280 與 1100 點寬均能縮至 820 點高")
    }

    private static func findScrollView(in view: NSView, matching: (NSScrollView) -> Bool = { _ in true }) -> NSScrollView? {
        if let scroll = view as? NSScrollView, matching(scroll) { return scroll }
        for child in view.subviews {
            if let scroll = findScrollView(in: child, matching: matching) { return scroll }
        }
        return nil
    }

    /// 直接驗選單在低高度時的行為。視窗留在幕後，傳入 --menu-snapshots 時保存頂端與底端。
    private static func testModeMenu(snapshots: String?) {
        let languagesAndModes: [(String, Int)] = [(L10n.source, 9), (L10n.source, 15), ("es", 15)]
        defer { L10n.use(L10n.source) }
        for (language, modeID) in languagesAndModes {
            L10n.use(language)
            let name = "收發模式選單（\(language)、模式 \(modeID)）"
            let size = CGSize(width: 368, height: 480)
            let menu = ModeMenuView(selectedID: modeID, standalone: false) { _ in }
            let host = NSHostingView(rootView: menu.frame(width: size.width, height: size.height)
                .environment(\.locale, Locale(identifier: language)))
            host.frame = CGRect(origin: .zero, size: size)
            let window = NSWindow(contentRect: host.frame, styleMask: .borderless, backing: .buffered, defer: false)
            window.appearance = NSAppearance(named: .darkAqua)
            window.contentView = host
            defer { window.contentView = nil }
            host.layoutSubtreeIfNeeded()
            Demo.spin(0.2)
            host.layoutSubtreeIfNeeded()
            guard let scroll = findScrollView(in: host), let list = scroll.documentView else {
                report(name, false, "選項超過 480 點時沒有可捲動的清單")
                continue
            }
            func save(_ edge: String) throws {
                guard let snapshots else { return }
                guard let rep = host.bitmapImageRepForCachingDisplay(in: host.bounds) else { throw CocoaError(.fileWriteUnknown) }
                host.cacheDisplay(in: host.bounds, to: rep)
                guard let png = rep.representation(using: .png, properties: [:]) else { throw CocoaError(.fileWriteUnknown) }
                let path = URL(fileURLWithPath: snapshots, isDirectory: true)
                    .appendingPathComponent("menu-\(language)-\(modeID)-\(edge).png")
                try png.write(to: path)
            }
            do {
                let top = scroll.documentVisibleRect
                try save("top")
                let end = NSPoint(x: 0, y: max(0, list.bounds.maxY - top.height))
                scroll.contentView.scroll(to: end)
                scroll.reflectScrolledClipView(scroll.contentView)
                Demo.spin(0.2)
                try save("bottom")
                let bottom = scroll.documentVisibleRect
                let fits = top.minY < 1 && bottom.minY > top.minY + 1 && abs(bottom.maxY - list.bounds.maxY) < 1
                report(name, fits, "可見 \(Int(top.height)) 點，完整選項高 \(Int(list.bounds.height)) 點，已捲到 \(Int(bottom.maxY)) 點")
            } catch {
                report(name, false, error.localizedDescription)
            }
        }
    }

    private static func testReceiveFamily(_ image: Data) {
        let name = "自動辨識普通、FM 標準、FM 窄與短波分頻 V2 接收"
        var cases: [(Int, VoiceLayout?)] = [(14, nil), (3, nil)]
        if Voice.available { cases += [(3, .standard), (14, .hfSplitV2), (3, .narrow), (11, nil)] }
        var audio = [Float]()
        var expected: [Int] = [], factors: [Double] = [], callsigns: [String] = []
        var expectedTags: [ContactTag?] = []
        for (index, entry) in cases.enumerated() {
            let (id, layout) = entry
            let call = "N" + String(index) + "RX"
            let tx = CoreTransmitter()
            guard let mode = Modes.find(id), tx.setMode(id),
                  tx.setDuplex(layout, modeID: id), let rgb = Demo.enlarge(image, to: mode.pictureSize) else {
                return report(name, false, "無法準備模式 " + String(id))
            }
            tx.setCallsign(call)
            var pictures = [Float]()
            for n in 0..<2 {
                let tag: ContactTag? = n == 0 ? (index.isMultiple(of: 2) ? .cq : .qsy(7_128_500)) : nil
                guard let frame = tx.encode(rgb: rgb, tag: tag) else { return report(name, false, "無法產生測試畫面") }
                pictures += frame.samples
                expected.append(id)
                callsigns.append(call)
                expectedTags.append(tag)
                factors.append(layout?.slowFactor ?? 1)
            }
            pictures += tx.finish()
            if let layout, let sender = VoiceSender(layout: layout, modeID: id) {
                let spoken = sender.process(speechLike(seconds: Double(pictures.count) / Double(NBTV.sampleRate)), source: .microphone) + sender.finish()
                if pictures.count < spoken.count { pictures += [Float](repeating: 0, count: spoken.count - pictures.count) }
                for i in spoken.indices { pictures[i] += spoken[i] }
            }
            audio += Demo.silence(seconds: 0.4) + pictures
        }
        audio += Demo.silence(seconds: 1)
        let settings = AppSettings(store: nil)
        settings.voiceEnabled = false
        settings.txModeID = 8
        let model = AppModel(settings: settings, live: true)
        setenv("NBTV_NO_DEVICES", "1", 1)
        model.start()
        model.debugStartReceiving()
        defer { model.shutdown() }
        var heardVoice = false
        let start = ProcessInfo.processInfo.systemUptime
        for offset in stride(from: 0, to: audio.count, by: 960) {
            if offset == 960 * 35 { settings.txModeID = 4 }  // The first picture is still arriving.
            model.debugReceive(Array(audio[offset..<min(audio.count, offset + 960)]))
            if offset % (960 * 10) == 0 {
                Demo.spin(0.001)
                heardVoice = heardVoice || model.voiceRxSynced
            }
        }
        Demo.spin(0.15)
        let frames = Array(model.history.reversed())
        let ok = frames.map(\.modeID) == expected && frames.map(\.airtimeFactor) == factors
            && frames.map(\.callsign) == callsigns && frames.map(\.contactTag) == expectedTags
            && zip(frames, factors).allSatisfy { ($0.radeV2SnrDb != nil) == ($1 != 1) }
            && heardVoice == Voice.available
        report(name, ok, String(format: "收到 %@，速率 %@，%@秒訊號用時 %.2f 秒",
                                frames.map { String($0.modeID) }.joined(separator: ","),
                                frames.map { String($0.airtimeFactor) }.joined(separator: ","),
                                String(format: "%.1f", Double(audio.count) / Double(NBTV.sampleRate)),
                                ProcessInfo.processInfo.systemUptime - start))
    }

    private static func testCoreLoopback(_ image: Data) {
        for mode in Modes.all where !mode.progressive {  // HQ 的逐組結果由 testHQ 檢查
            let tx = CoreTransmitter()
            tx.setMode(mode.id)
            tx.setCallsign("n0call")
            var audio = Demo.silence(seconds: 0.3)
            var previews: [Data] = []
            // 畫面的大小跟著模式：測試圖是 96×72，畫面比較大的模式（15）每個像素重複放大
            let picture = Demo.enlarge(image, to: mode.pictureSize) ?? image
            for _ in 0..<2 {
                guard let frame = tx.encode(rgb: picture) else {
                    report("核心收發（\(mode.name)）", false, "編碼失敗")
                    return
                }
                audio += frame.samples
                previews.append(frame.preview)
            }
            audio += tx.finish() + Demo.silence(seconds: 0.5)
            let frames = Demo.receive(audio).flatMap(\.frames)
            let good = frames.filter {
                $0.decoded && $0.headerOK && $0.callsign == "N0CALL" && $0.modeID == mode.id && $0.rgb?.count == mode.pictureSize.rgbBytes
            }
            // 收到的畫面和發射端的預覽只差削波失真；用錯模型的話解出來的只是雜訊，差得很遠
            let worst = zip(good, previews).map { difference($0.rgb ?? Data(), $1) }.max() ?? 255
            report("核心收發（\(mode.label)）", good.count == 2 && worst < 3,
                   String(format: "收到 %d/2 張，和預覽平均差 %.1f／255", good.count, worst))
        }
    }

    /// 短波多路徑天波傳播與收發機失真測試（參考 ITU-R F.1487 與 FreeDV radae 的 ch 模擬器）：
    ///   * MPP（2 ms／1 Hz）複合失真：雙路徑瑞利衰落＋線性頻率漂移＋功放 Hilbert 削波＋脈衝雜訊＋300–2600 Hz 窄通帶
    ///   * MPD（4 ms／2 Hz）劇烈電離層擾動（接近符號保護區間上限）
    ///   * MPP 8 dB 下的靜態多幀合併畫質增益
    private static func testHfChannel(_ coffee: Data, _ rocket: Data) {
        let name = "短波多路徑衰落、頻率漂移與收發機失真的收訊"
        var problems: [String] = []
        var details: [String] = []

        func withSilence(_ signal: [Float], lead: Double = 0.5, trail: Double = 0.6) -> [Float] {
            Demo.silence(seconds: lead) + signal + Demo.silence(seconds: trail)
        }
        func encodeFrames(modeID: Int, rgb: Data, count: Int, groups: Int = 0, duplex: VoiceLayout? = nil) -> [Float]? {
            let tx = CoreTransmitter()
            guard tx.setMode(modeID) else { return nil }
            if groups > 0 { tx.setHQGroups(groups) }
            tx.setCallsign("N0CALL")
            if let duplex { _ = tx.setDuplex(duplex, modeID: modeID) }
            var out: [Float] = []
            for _ in 0..<count {
                guard let f = tx.encode(rgb: rgb) else { return nil }
                out += f.samples
            }
            out += tx.finish()
            return out
        }

        // 1. 基本白雜訊＋頻偏與純雜訊不誤觸發
        if let single = encodeFrames(modeID: 11, rgb: rocket, count: 1) {
            let rx = Demo.radioChannel(withSilence(single, lead: 0.6, trail: 0.6), signalPower: Demo.power(single), snrDb: 14.0, shiftHz: 12.0, outputLevelDb: -18.0)
            let frames = Demo.receive(rx).flatMap(\.frames)
            if frames.count != 1 || !frames[0].decoded || frames[0].callsign != "N0CALL" {
                problems.append("AWGN 14 dB／+12 Hz 應解出 1 幀，實際 \(frames.count) 幀")
            } else if abs(frames[0].snrDb - 14.0) >= 3.0 || abs(frames[0].offsetHz - 12.0) >= 3.0 {
                problems.append(String(format: "AWGN 量到訊雜比 %.1f dB、頻偏 %.1f Hz", frames[0].snrDb, frames[0].offsetHz))
            }
        } else {
            problems.append("模式 11 編碼失敗")
        }
        let pureNoise = Demo.radioChannel(Demo.silence(seconds: 6), signalPower: 0, snrDb: nil, shiftHz: 0, seed: 7)
        if !Demo.receive(pureNoise).flatMap(\.frames).isEmpty { problems.append("只有雜訊時誤解出了畫面") }

        // 2. MPP（2 ms／1 Hz）複合短波失真：模式 11 與模式 8（192×144 漸進 2 組）
        var mpp = Demo.HfChannelSpec.mpp(snrDb: 12.0)
        mpp.offsetHz = -14.0
        mpp.driftHzPerSec = 0.25
        mpp.clipDb = 4.5
        mpp.impulseRate = 1.5
        mpp.impulseDb = 18.0
        mpp.impulseMs = 12.0
        mpp.passbandLowHz = 300.0
        mpp.passbandHighHz = 2600.0
        mpp.seed = 202601
        if let m11Four = encodeFrames(modeID: 11, rgb: rocket, count: 4) {
            let frames = Demo.receive(Demo.hfChannel(withSilence(m11Four), signalPower: Demo.power(m11Four), spec: mpp)).flatMap(\.frames)
            let good = frames.filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" && $0.rgb != nil }
            if good.count < 3 {
                problems.append("MPP 複合失真下模式 11 只解出 \(good.count)/4 幀")
            } else if let rgb = good.last?.rgb {
                let err = difference(rgb, rocket)
                if err > 24.0 { problems.append(String(format: "MPP 複合失真下模式 11 平均像素誤差過大：%.1f／255", err)) }
                details.append(String(format: "MPP 複合失真（2 ms／1 Hz、漂移 +0.25 Hz/s、削波 4.5 dB、脈衝雜訊）：模式 11 %d/4 張、平均差 %.1f／255", good.count, err))
            }
        }
        if let m8 = Modes.find(8), let rocket192 = Demo.enlarge(rocket, to: m8.pictureSize),
           let m8Pic = encodeFrames(modeID: 8, rgb: rocket192, count: 1, groups: 2) {
            var mpp8 = mpp
            mpp8.seed = 202608
            let frames = Demo.receive(Demo.hfChannel(withSilence(m8Pic), signalPower: Demo.power(m8Pic), spec: mpp8)).flatMap(\.frames)
            if frames.count != 2 || frames.last?.decoded != true || frames.last?.hqReceived != 2 || frames.last?.rgb == nil {
                problems.append("MPP 複合失真下模式 8 收到 \(frames.count) 幀（組數 \(frames.last?.hqReceived ?? 0)/2）")
            } else if let rgb = frames.last?.rgb {
                let err8 = difference(rgb, rocket192)
                if err8 > 25.0 { problems.append(String(format: "MPP 複合失真下模式 8 平均像素誤差過大：%.1f／255", err8)) }
                details.append(String(format: "模式 8（192×144 漸進 2/2 組）平均差 %.1f／255", err8))
            }
        }

        // 3. MPD（4 ms／2 Hz）劇烈電離層擾動
        var mpd = Demo.HfChannelSpec.mpd(snrDb: 14.0)
        mpd.offsetHz = 19.0
        mpd.driftHzPerSec = -0.2
        mpd.seed = 202602
        if let m11Four = encodeFrames(modeID: 11, rgb: coffee, count: 4) {
            let frames = Demo.receive(Demo.hfChannel(withSilence(m11Four), signalPower: Demo.power(m11Four), spec: mpd)).flatMap(\.frames)
            let good = frames.filter { $0.decoded && $0.headerOK && $0.rgb != nil }
            if good.count < 3 {
                problems.append("MPD（4 ms／2 Hz）下模式 11 只解出 \(good.count)/4 幀")
            } else if let rgb = good.last?.rgb {
                let errMpd = difference(rgb, coffee)
                if errMpd > 26.0 { problems.append(String(format: "MPD（4 ms／2 Hz）下模式 11 平均像素誤差過大：%.1f／255", errMpd)) }
                details.append(String(format: "MPD（4 ms／2 Hz）%d/4 張、平均差 %.1f／255", good.count, errMpd))
            }
        }

        // 4. MPP 8 dB 多路徑衰落下的靜態多幀合併
        var mppWeak = Demo.HfChannelSpec.mpp(snrDb: 8.0)
        mppWeak.offsetHz = 8.0
        mppWeak.seed = 202603
        if let six = encodeFrames(modeID: 11, rgb: rocket, count: 6) {
            let fadedSix = Demo.hfChannel(withSilence(six), signalPower: Demo.power(six), spec: mppWeak)
            func decodeSix(merging: Bool) -> [Data] {
                let rx = CoreReceiver()
                rx.setMerging(merging)
                return Demo.receive(fadedSix, receiver: rx).flatMap(\.frames).filter { $0.decoded && $0.modeID == 11 }.compactMap(\.rgb)
            }
            let plain = decodeSix(merging: false), merged = decodeSix(merging: true)
            if plain.count != 6 || merged.count != 6 {
                problems.append("MPP 8 dB 多幀合併收到 \(plain.count)／\(merged.count) 張，預期各 6 張")
            } else {
                let before = plain[3...].map { difference($0, rocket) }.reduce(0, +) / 3.0
                let after = merged[3...].map { difference($0, rocket) }.reduce(0, +) / 3.0
                if plain[0] != merged[0] || !(after + 0.15 < before) {
                    problems.append(String(format: "MPP 8 dB 下多幀合併未明顯改善畫質：單幀 %.2f、合併 %.2f", before, after))
                } else {
                    details.append(String(format: "MPP 8 dB 合併後平均差 %.1f→%.1f／255", before, after))
                }
            }
        }

        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
    }

    /// 模式 4、5、6、7：給 FM 用的大畫面，幀裡沒有導頻（同樣的時間多送 2 成的資料）。
    ///   * 模式表：四個都是 192×144、沒有導頻，每張 1.01、2.29、2.88、4.43 秒；模式 5 和 15 用的是同一個模型
    ///   * 選單：排在模式 15 後面自成一組，由快到慢；各處的說明寫得出它是哪一種
    ///     （畫面是 96×72、同樣沒有導頻的模式 3 另成一組，見 testFastFM）
    ///   * 一幀接一幀地送，中間換模式（15 → 5 → 7）：每一幀都要收到，模式與畫面都對
    ///     （核心的收發在「核心收發」那一項每個模式各跑過一次；這裡看的是連續發射中換成另一種幀）
    private static func testPilotFree(_ image: Data) {
        let name = "FM 無導頻的大畫面（模式 4 到 7）"
        let expected: [(id: Int, seconds: Double, tier: String)] = [(4, 1.013, "快速"), (5, 2.293, "標準"), (6, 2.880, "較細"), (7, 4.427, "細緻")]
        var problems: [String] = []
        var details: [String] = []
        let large = PictureSize(width: 192, height: 144)
        for item in expected {
            guard let mode = Modes.find(item.id) else {
                problems.append("app 裡沒有模式 \(item.id)（少了它的權重檔）")
                continue
            }
            if !mode.pilotFree || !mode.largePicture || mode.pictureSize != large { problems.append("模式 \(item.id) 不是沒有導頻的大畫面") }
            if abs(mode.frameSeconds - item.seconds) > 0.001 { problems.append(String(format: "模式 %d 每張 %.3f 秒", item.id, mode.frameSeconds)) }
            if mode.label != "模式 \(item.id) · FM 無導頻" || mode.menuDetail != item.tier || mode.contentText != "192×144"
                || !mode.summary.contains("沒有導頻") || !mode.summary.contains(mode.modelName) {
                problems.append("模式 \(item.id) 的說明是「\(mode.label)」「\(mode.menuDetail)」「\(mode.contentText)」「\(mode.summary)」")
            }
            details.append("\(mode.label)：\(mode.secondsText)、\(mode.menuDetail)、模型 \(mode.modelName)")
        }
        // 有導頻的模式都不能被當成這一類（沒有導頻的另外只有模式 3，它的畫面是 96×72）
        for mode in Modes.all where !expected.contains(where: { $0.id == mode.id }) && mode.pilotFree && mode.id != 3 {
            problems.append("\(mode.name) 被當成沒有導頻的")
        }
        if let five = Modes.find(5), let fifteen = Modes.find(15) {
            if five.modelName != fifteen.modelName || five.learnedValues != fifteen.learnedValues { problems.append("模式 5 和 15 用的不是同一個模型") }
            if five.frameSeconds >= fifteen.frameSeconds { problems.append("模式 5 沒有比模式 15 快") }
        }
        let tailIDs = Array(Modes.menuOrder.map(\.id).suffix(5))
        if tailIDs != [15, 4, 5, 6, 7] { problems.append("選單最後五個是模式 \(tailIDs)，應該是 15、4、5、6、7") }

        // 連續發射中換模式：15（有導頻）→ 5 → 7，各兩幀，中間沒有空檔
        if problems.isEmpty, let picture = Demo.enlarge(image, to: large) {
            let tx = CoreTransmitter()
            tx.setCallsign("n0call")
            var audio = Demo.silence(seconds: 0.3)
            var sent: [Int] = []
            for id in [15, 5, 7] {
                tx.setMode(id)
                for _ in 0..<2 {
                    guard let frame = tx.encode(rgb: picture) else {
                        problems.append("模式 \(id) 編碼失敗")
                        break
                    }
                    audio += frame.samples
                    sent.append(id)
                }
            }
            audio += tx.finish() + Demo.silence(seconds: 0.5)
            let got = Demo.receive(audio).flatMap(\.frames).filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" && $0.rgb?.count == large.rgbBytes }
            if got.map(\.modeID) != sent { problems.append("送的是模式 \(sent)，收到的是 \(got.map(\.modeID))") }
            details.append("連續送模式 15、5、7 各兩幀：收到 \(got.count)/\(sent.count) 張")
        }
        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
    }

    /// 模式 3、4：沒有導頻的幀裡快的兩個，用的都是加寬的模型。
    ///   * 模式表與說明：模式 3 的畫面是 96×72、每張 0.667 秒（和模式 14 一樣長），選單裡自成一組、排在一般的模式後面；
    ///     模式 4 是 192×144、每張 1.013 秒
    ///   * 預覽另外解：只有模式 4 要（解一張比半幀還久）。另外解出來的和編碼時順便解的逐位元組相同
    ///   * 一幀接一幀地送，中間換模式與畫面大小（14 → 3 → 4 → 3）：每一幀都要收到，模式與大小都對
    ///   * 整個發射流程用模式 4（app 的狀態物件、模擬的音訊輸出照實際的時間取走取樣、記錄用的 PTT）：連續送幾張，
    ///     輸出佇列中途不能空掉（準備一張要比一幀快：預覽的解碼不能擋住編碼）；發射中看得到 192×144 的預覽，
    ///     而且就是其中一張解回來的樣子；每一張都解得回來。
    ///     校準時一邊解上一張預覽、一邊編下一張；編碼超過一幀的六成時，連續發射可能接不上：
    ///     那就只看流程走得完、畫面解得回來，不檢查佇列有沒有空掉
    /// 整項把推論限制成一條執行緒（核心平常會分給幾條執行緒一起算）：等於一台核心少的電腦。
    /// 開發用的 Mac 上八條執行緒算一張模式 4 只要 0.2 秒，預覽分不分開都接得上，那樣就測不出這一項要看的東西。
    private static func testFastFM(_ image: Data, _ other: Data) {
        let name = "FM 無導頻的快速模式（模式 3、4）"
        guard let three = Modes.find(3), let four = Modes.find(4), let fourteen = Modes.find(14) else {
            report(name, false, "app 裡沒有模式 3、4 或 14（少了權重檔）")
            return
        }
        NBTV.setInferenceThreads(1)
        defer { NBTV.setInferenceThreads(0) }   // 0：回到預設
        var problems: [String] = []
        var details: [String] = []
        let large = PictureSize(width: 192, height: 144)

        // 模式表與說明
        if !three.pilotFree || three.largePicture || three.pictureSize != .standard { problems.append("模式 3 不是 96×72、沒有導頻的") }
        if abs(three.frameSeconds - 0.667) > 0.001 || three.frameSymbols != fourteen.frameSymbols {
            problems.append(String(format: "模式 3 每張 %.3f 秒、%d 個符號（模式 14 是 %d 個）", three.frameSeconds, three.frameSymbols, fourteen.frameSymbols))
        }
        if three.learnedValues != 1728 || !three.largeModel { problems.append("模式 3 的模型是 \(three.learnedValues) 個值\(three.largeModel ? "" : "、不是加寬的")") }
        if three.label != "模式 3 · FM 無導頻" || three.menuDetail != "快速" || three.contentText != "大型網路"
            || !three.summary.contains("沒有導頻") || three.summary.contains("大畫面") || !three.summary.contains(three.modelName) {
            problems.append("模式 3 的說明是「\(three.label)」「\(three.menuDetail)」「\(three.contentText)」「\(three.summary)」")
        }
        if !four.pilotFree || four.pictureSize != large || abs(four.frameSeconds - 1.013) > 0.001 || four.learnedValues != 3024 || !four.largeModel {
            problems.append(String(format: "模式 4 是 %@、每張 %.3f 秒、%d 個值", four.pictureSize.text, four.frameSeconds, four.learnedValues))
        }
        if three.modelName == four.modelName || three.modelName == fourteen.modelName { problems.append("模式 3、4、14 用的模型有重複的") }
        // 選單：一般的模式（96×72、有導頻）之後就是模式 3，再來才是大畫面的幾個
        let order = Modes.menuOrder.map(\.id)
        if let at = order.firstIndex(of: 3) {
            let before = Modes.menuOrder.prefix(at), after = Modes.menuOrder.suffix(from: at + 1)
            if before.contains(where: { $0.fm }) || after.contains(where: { !$0.largePicture }) {
                problems.append("選單的順序是 \(order)：模式 3 應該接在一般的模式後面、大畫面的前面")
            }
        } else {
            problems.append("選單裡沒有模式 3")
        }
        // 預覽另外解：快速大畫面的模式 2 與模式 4
        let apart = Modes.all.filter(\.previewApart).map(\.id)
        if Set(apart) != [2, 4] { problems.append("預覽另外解的模式是 \(apart)，應該是模式 2、4") }
        details.append("\(three.label)：\(three.secondsText)、模型 \(three.modelName)；\(four.label)：\(four.secondsText)、模型 \(four.modelName)")

        // 連續發射中換模式與畫面大小；模式 4 的預覽另外解
        if problems.isEmpty, let big = Demo.enlarge(image, to: large) {
            let tx = CoreTransmitter(), reference = CoreTransmitter()
            tx.setCallsign("n0call")
            reference.setCallsign("n0call")
            var audio = Demo.silence(seconds: 0.3)
            var sent: [(id: Int, bytes: Int)] = []
            for id in [14, 3, 4, 3] {
                tx.setMode(id)
                let picture = id == 4 ? big : image
                guard let frame = tx.encode(rgb: picture, previewApart: id == 4) else {
                    problems.append("模式 \(id) 編碼失敗")
                    break
                }
                audio += frame.samples
                sent.append((id, picture.count))
                if id == 4 {
                    // 另外解出來的預覽，和另一個發射機編同一張時順便解的要一模一樣
                    reference.setMode(4)
                    let together = reference.encode(rgb: big)?.preview
                    let alone = LearnedModel.preview(values: frame.values, modeID: 4)
                    if !frame.preview.isEmpty || frame.values.count != four.learnedValues { problems.append("模式 4 編碼時還是解了預覽，或沒有給通道值") }
                    if alone == nil || alone != together { problems.append("模式 4 另外解的預覽和編碼時順便解的不一樣") }
                    if LearnedModel.preview(values: Array(frame.values.dropLast()), modeID: 4) != nil || LearnedModel.preview(values: frame.values, modeID: 5) != nil {
                        problems.append("通道值的個數對不上，還是解出了預覽")
                    }
                } else if frame.preview.count != picture.count || !frame.values.isEmpty {
                    problems.append("模式 \(id) 的預覽是 \(frame.preview.count) 位元組")
                }
            }
            audio += tx.finish() + Demo.silence(seconds: 0.5)
            let got = Demo.receive(audio).flatMap(\.frames).filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }
            if got.map(\.modeID) != sent.map(\.id) || got.map({ $0.rgb?.count ?? 0 }) != sent.map(\.bytes) {
                problems.append("送的是模式 \(sent.map(\.id))，收到的是 \(got.map(\.modeID))（畫面 \(got.map { $0.rgb?.count ?? 0 }) 位元組）")
            }
            details.append("連續送模式 14、3、4、3：收到 \(got.count)/\(sent.count) 張，大小都對")
        }

        // 整個發射流程：模式 4
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-fm4-\(getpid()).mp4")
        defer { try? FileManager.default.removeItem(at: url) }
        guard let cg = NBTV.image(fromRGB: Demo.enlarge(other, to: large) ?? other), Demo.makeVideo(at: url, from: cg, seconds: 3, fps: 10) else {
            report(name, false, "示範影片做不出來")
            return
        }
        setenv("NBTV_NO_DEVICES", "1", 1)   // 狀態物件啟動時不開輸入裝置與鏡頭
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.sourceKind = .video
        settings.loopVideo = true
        settings.txModeID = 4
        let ptt = RecordingPTT()
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let sent = SampleCollector()
        model.debugUseSimulatedOutput { sent.append($0) }
        var traces: [String] = []
        let previousTrace = AppModel.trace
        AppModel.trace = { traces.append($0) }
        defer { AppModel.trace = previousTrace }
        model.start()
        defer { model.shutdown() }
        var opened: Bool?
        model.openVideo(url) { opened = $0 }
        guard Demo.wait(timeout: 10, until: { opened != nil }), opened == true, Demo.wait(timeout: 10, until: { model.canTransmit }),
              Demo.wait(timeout: 5, until: { bytes(of: model.sourcePreview)?.count == large.rgbBytes }) else {
            report(name, false, problems.isEmpty ? "選了模式 4，預覽卻一直不是 192×144（或影片開不起來）" : problems.joined(separator: "；"))
            return
        }
        // 用同一影片的畫面與兩條並行的推論工作，獨立量出編碼餘裕。單次沒有預覽的編碼會高估共用 VM 的速度。
        let benchmark = CoreTransmitter()
        guard let picture = bytes(of: model.sourcePreview), benchmark.setMode(four.id),
              let seed = benchmark.encode(rgb: picture, previewApart: true) else {
            return report(name, false, "無法產生模式 4 的校準幀")
        }
        let previewQueue = DispatchQueue(label: "nbtv.selftest.fm-preview", qos: .userInitiated)
        var encodeSeconds = 0.0
        for _ in 0..<3 {
            let preview = DispatchWorkItem { _ = LearnedModel.preview(values: seed.values, modeID: four.id) }
            previewQueue.async(execute: preview)
            let began = ProcessInfo.processInfo.systemUptime
            let frame = benchmark.encode(rgb: picture, previewApart: true)
            encodeSeconds = max(encodeSeconds, ProcessInfo.processInfo.systemUptime - began)
            preview.wait()
            guard frame != nil else { return report(name, false, "模式 4 校準編碼失敗") }
        }
        _ = sent.take()
        // 校準有充足餘裕才檢查實際輸出期限；所有機器都要驗證發射、預覽與接收。
        let fastEnough = encodeSeconds < 0.6 * four.frameSeconds
        let wanted = fastEnough ? 4 : 2
        model.startTransmit()
        // 發射中要看得到 192×144 的預覽
        var onAir: Data?
        let sentEnough = Demo.wait(timeout: fastEnough ? 40 : 180) {
            if let preview = bytes(of: model.txPreview), preview.count == large.rgbBytes { onAir = preview }
            return (model.txFramesSent >= wanted && (fastEnough || onAir != nil)) || model.txPhase == .idle
        }
        if !sentEnough || model.txPhase == .idle { problems.append("模式 4 沒有連續送出 \(wanted) 張" + (model.notice.map { "（\($0)）" } ?? "")) }
        if onAir == nil { problems.append("模式 4 發射中一直沒有預覽") }
        model.stopTransmit()
        _ = Demo.wait(timeout: 15) { model.txPhase == .idle }
        let frames = Demo.receive(sent.take() + Demo.silence(seconds: 0.5)).flatMap(\.frames).filter { $0.decoded }
        if frames.count < wanted || frames.contains(where: { $0.modeID != 4 || $0.rgb?.count != large.rgbBytes }) {
            problems.append("模式 4 送出去的幀解回來 \(frames.count) 張，模式是 \(frames.map(\.modeID))")
        }
        // 預覽是某一張「沒有雜訊時對方看到的樣子」：和解回來的其中一張幾乎相同
        if let onAir, let closest = frames.compactMap({ $0.rgb.map { difference($0, onAir) } }).min() {
            if closest > 6 { problems.append(String(format: "發射中的預覽和解回來的每一張都差很多（最接近的平均差 %.1f）", closest)) }
            details.append(String(format: "模式 4 發射：解回來 %d 張，預覽和其中一張平均差 %.1f／255", frames.count, closest))
        }
        // 輸出佇列中途沒有空掉、預覽是另外解的
        let ending = traces.last { $0.hasPrefix("發射結束") } ?? ""
        let apartCount = traces.filter { $0.contains("的預覽另外解好了") }.count
        if apartCount == 0 { problems.append("模式 4 的預覽不是另外解的") }
        let prepare = traces.compactMap { line -> Double? in
            guard let range = line.range(of: "編碼 "), let end = line.range(of: " 毫秒", range: range.upperBound..<line.endIndex) else { return nil }
            return Double(line[range.upperBound..<end.lowerBound])
        }
        if fastEnough {
            if !ending.contains("中途空掉 0 次") { problems.append("輸出佇列中途空掉了（\(ending.isEmpty ? "沒有結束的紀錄" : ending)）") }
            if let slowest = prepare.max() {
                if slowest > four.frameSeconds * 1000 { problems.append(String(format: "模式 4 編一張花了 %.0f 毫秒，比一幀還久", slowest)) }
                details.append(String(format: "編碼最久 %.0f 毫秒（一幀 %.0f 毫秒），預覽另外解了 %d 張，輸出佇列沒有空掉", slowest, four.frameSeconds * 1000, apartCount))
            }
        } else {
            details.append(String(format: "這台電腦編一張模式 4 要 %.0f 毫秒（一幀 %.0f 毫秒），太慢：只看流程走得完，沒有檢查輸出佇列有沒有空掉（%@）",
                                  encodeSeconds * 1000, four.frameSeconds * 1000, ending))
        }
        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
    }

    /// 模式 15：給 VHF／UHF 的 FM 語音通道用的大畫面（192×144）。畫面的大小跟著模式走的每一段都要對：
    ///   * 模式表：模式 15 的畫面是 192×144，模式 11–14 是 96×72；選單裡有導頻的模式它排在最後，說明寫著大小
    ///   * 一張 RGB 的畫面由長度看出大小，兩種都做得出影像；編碼器只收目前這個模式的大小
    ///   * 來源畫面縮成 192×144；字印在 192×144 的畫面上，字帶佔的比例和 96×72 的相同
    ///   * 收到的 192×144 畫面進了「最近收到」，存成圖檔也是 192×144
    ///   * 整個發射流程（app 的狀態物件、模擬的音訊輸出、記錄用的 PTT）：選了模式 15，預覽就是 192×144；
    ///     送出去的幀解回來是模式 15、192×144，而且就是預覽的樣子；換回模式 11，預覽變回 96×72
    private static func testLargePicture(_ image: Data, _ other: Data) {
        let name = "FM 大畫面（模式 15）：畫面大小跟著模式"
        guard let mode = Modes.find(15) else {
            report(name, false, "app 裡沒有模式 15（少了它的權重檔）")
            return
        }
        var problems: [String] = []
        var details: [String] = []
        let large = mode.pictureSize

        // 模式表與說明
        if large != PictureSize(width: 192, height: 144) || !mode.largePicture { problems.append("模式 15 的畫面是 \(large.text)") }
        for standard in Modes.all where standard.id != 15 && standard.id != 2 && !standard.progressive && !standard.pilotFree && standard.pictureSize != .standard {
            problems.append("\(standard.name) 的畫面是 \(standard.pictureSize.text)")
        }
        // 選單裡有導頻的模式排到模式 15 為止，後面只剩幀裡沒有導頻的那一組（見 testPilotFree）
        if Modes.menuOrder.filter({ !$0.pilotFree }).last?.id != 15 { problems.append("選單裡有導頻的模式最後一個不是模式 15") }
        if mode.label != "模式 15 · FM 大畫面" || mode.contentText != "192×144" || !mode.summary.contains("192×144") || !mode.summary.contains(mode.modelName) {
            problems.append("說明是「\(mode.label)」「\(mode.contentText)」「\(mode.summary)」")
        }
        if !NBTV.pictureSizes.contains(.standard) || !NBTV.pictureSizes.contains(large) || !NBTV.pictureSizes.contains(PictureSize(width: 288, height: 216)) {
            problems.append("畫面的大小有 \(NBTV.pictureSizes.map(\.text))")
        }

        // 由長度看出大小
        guard let big = Demo.enlarge(image, to: large), big.count == large.rgbBytes else {
            report(name, false, "測試圖放大不成 \(large.text)")
            return
        }
        if NBTV.pictureSize(ofRGB: image) != .standard || NBTV.pictureSize(ofRGB: big) != large || NBTV.pictureSize(ofRGB: Data(count: 100)) != nil {
            problems.append("由長度認畫面的大小認錯了")
        }
        if let cg = NBTV.image(fromRGB: big) {
            if cg.width != large.width || cg.height != large.height || bytes(of: cg) != big { problems.append("192×144 的影像是 \(cg.width)×\(cg.height)") }
        } else {
            problems.append("192×144 的畫面做不出影像")
        }
        if NBTV.image(fromRGB: Data(count: 100)) != nil { problems.append("長度不對的資料也做出了影像") }

        // 編碼器只收目前這個模式的大小
        let tx = CoreTransmitter()
        tx.setCallsign("N0CALL")
        if !tx.setMode(15) || tx.pictureSize != large || tx.encode(rgb: image) != nil { problems.append("模式 15 收下了 96×72 的畫面") }
        if !tx.setMode(11) || tx.pictureSize != .standard || tx.encode(rgb: big) != nil { problems.append("模式 11 收下了 192×144 的畫面") }
        if tx.setMode(99) || tx.pictureSize != .standard { problems.append("換到不存在的模式之後，畫面的大小變了") }

        // 縮放：任意大小 → 192×144；兩種大小之間互換
        if let cg = NBTV.image(fromRGB: big), let same = FrameScaler.scale(cg, mode: .fill, size: large) {
            if same.count != large.rgbBytes || difference(same, big) > 1 { problems.append(String(format: "192×144 縮成 192×144 差了 %.2f", difference(same, big))) }
        } else {
            problems.append("縮不出 192×144 的畫面")
        }
        if let up = FrameScaler.resize(image, to: large), let down = FrameScaler.resize(big, to: .standard) {
            // 縮回來不會逐位元相同（重新取樣）；換成別張圖的話會差到 30 以上
            if up.count != large.rgbBytes || down.count != NBTV.rgbBytes || difference(down, image) > 8 {
                problems.append(String(format: "兩種大小互換：%d、%d 位元組，縮回來和原圖差 %.2f", up.count, down.count, difference(down, image)))
            }
        } else {
            problems.append("兩種大小之間換不過去")
        }
        if FrameScaler.resize(image, to: .standard) != image || FrameScaler.resize(Data(count: 100), to: large) != nil { problems.append("resize 該原樣回傳或回傳 nil 的沒有照做") }

        // 畫布：192×144 的字帶是 96×72 的兩倍高（佔畫面的比例相同），字帶以外一個位元組都不動
        let style = CanvasStyle(text: "CQ N0CALL", position: .bottom)
        if let small = CanvasLayer(style: style), let layer = CanvasLayer(style: style, size: large) {
            if layer.size != large || small.size != .standard || layer.lines != small.lines || layer.fontSize != small.fontSize
                || layer.rows.lowerBound != 2 * small.rows.lowerBound || layer.rows.upperBound != 2 * small.rows.upperBound {
                problems.append("192×144 的字帶在第 \(layer.rows.lowerBound)–\(layer.rows.upperBound - 1) 列（96×72 的是 \(small.rows.lowerBound)–\(small.rows.upperBound - 1)）")
            }
            let gray = Data(repeating: 128, count: large.rgbBytes)
            let stamped = layer.apply(to: gray)
            var bright = 0
            for index in (layer.rows.lowerBound * large.width)..<(layer.rows.upperBound * large.width)
            where Int(stamped[3 * index]) + Int(stamped[3 * index + 1]) + Int(stamped[3 * index + 2]) > 3 * 225 { bright += 1 }
            if difference(stamped, gray, rows: 0..<layer.rows.lowerBound) != 0 { problems.append("192×144：字帶以外的畫面被改了") }
            if bright < 600 { problems.append("192×144：字帶裡亮的只有 \(bright) 點") }
            // 大小不對的畫面原樣回傳，不會印歪
            if layer.apply(to: image) != image || small.apply(to: big) != big { problems.append("圖層印到了大小不對的畫面上") }
            details.append("字帶 \(layer.rows.count) 列（96×72 的是 \(small.rows.count) 列）、亮 \(bright) 點")
        } else {
            problems.append("做不出 192×144 的圖層")
        }

        // 收到的 192×144 畫面：進「最近收到」，存成圖檔也是 192×144
        var audio = Demo.silence(seconds: 0.3)
        tx.setMode(15)
        if let frame = tx.encode(rgb: big) { audio += frame.samples }
        audio += tx.finish() + Demo.silence(seconds: 0.5)
        let history = AppModel(settings: AppSettings(store: nil), live: false)
        for frame in Demo.receive(audio).flatMap(\.frames) { history.add(frame, time: Date()) }
        if let shown = history.displayedFrame, shown.modeID == 15 {
            if shown.image.width != large.width || shown.image.height != large.height { problems.append("收到的畫面是 \(shown.image.width)×\(shown.image.height)") }
            let source = AppModel.exportFile(for: shown).flatMap { CGImageSourceCreateWithData($0.data as CFData, nil) }
            if let saved = source.flatMap({ CGImageSourceCreateImageAtIndex($0, 0, nil) }) {
                if saved.width != large.width || saved.height != large.height { problems.append("存出來的圖檔是 \(saved.width)×\(saved.height)") }
            } else {
                problems.append("收到的大畫面存不成圖檔")
            }
        } else {
            problems.append("模式 15 的幀沒有進「最近收到」")
        }

        // 整個發射流程
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-fm-\(getpid()).mp4")
        defer { try? FileManager.default.removeItem(at: url) }
        guard let cg = NBTV.image(fromRGB: Demo.enlarge(other, to: large) ?? other), Demo.makeVideo(at: url, from: cg, seconds: 3, fps: 10) else {
            report(name, false, "示範影片做不出來")
            return
        }
        setenv("NBTV_NO_DEVICES", "1", 1)   // 狀態物件啟動時不開輸入裝置與鏡頭
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.sourceKind = .video
        settings.loopVideo = true
        settings.txModeID = 15
        let ptt = RecordingPTT()
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let sent = SampleCollector()
        model.debugUseSimulatedOutput { sent.append($0) }
        model.start()
        defer { model.shutdown() }
        var opened: Bool?
        model.openVideo(url) { opened = $0 }
        guard Demo.wait(timeout: 10, until: { opened != nil }), opened == true, Demo.wait(timeout: 10, until: { model.canTransmit }),
              Demo.wait(timeout: 5, until: { bytes(of: model.sourcePreview)?.count == large.rgbBytes }) else {
            report(name, false, problems.isEmpty ? "選了模式 15，預覽卻一直不是 192×144（或影片開不起來）" : problems.joined(separator: "；"))
            return
        }
        if model.txPictureSize != large { problems.append("送出的大小是 \(model.txPictureSize.text)") }
        // 循環播放的影片一開就在播（這支影片的畫面上下移動），預覽一直在變。先停住：按下發射時第一張取的是那一刻的那一格，
        // 影片在那之後才接著播（見 goOnAir），所以送出去的第一張就是停住時預覽的那一格。不停住的話，從記下預覽到取第一張之間
        // 影片會往下走，電腦慢的時候走得多，比的就不是同一格了（CI 的 Intel Mac 上差到 29.6）。
        _ = Demo.wait(timeout: 2, until: { model.videoPlaying })
        if model.videoPlaying { model.toggleVideoPlayback() }
        // 停住之後預覽還可能再換一次（來源在動時每秒最多更新 5 次）：等它連續 0.5 秒沒有變
        var still = bytes(of: model.sourcePreview)
        var stillSince = Date()
        _ = Demo.wait(timeout: 5) {
            let now = bytes(of: model.sourcePreview)
            if now != still {
                still = now
                stillSince = Date()
            }
            return Date().timeIntervalSince(stillSince) >= 0.5
        }
        guard !model.videoPlaying, let preview = still, preview.count == large.rgbBytes else {
            report(name, false, (problems + ["影片停不住，或停住之後預覽不是 192×144"]).joined(separator: "；"))
            return
        }
        // 畫布開著：預覽上的字是照 192×144 印的
        model.setCanvasEnabled(true)
        if !Demo.wait(timeout: 5, until: { bytes(of: model.sourcePreview) != preview }) { problems.append("打開畫布之後預覽沒有變") }
        let stampedPreview = bytes(of: model.sourcePreview) ?? preview
        if stampedPreview.count != large.rgbBytes { problems.append("打開畫布之後預覽變成 \(stampedPreview.count) 位元組") }
        _ = sent.take()
        model.startTransmit()
        if !Demo.wait(timeout: 20, until: { model.txFramesSent >= 2 || model.txPhase == .idle }) || model.txPhase == .idle {
            problems.append("模式 15 沒有送出畫面" + (model.notice.map { "（\($0)）" } ?? ""))
        }
        if let onAir = bytes(of: model.txPreview), onAir.count != large.rgbBytes { problems.append("發射中的預覽是 \(onAir.count) 位元組") }
        model.stopTransmit()
        _ = Demo.wait(timeout: 15) { model.txPhase == .idle }
        let frames = Demo.receive(sent.take() + Demo.silence(seconds: 0.5)).flatMap(\.frames).filter { $0.decoded }
        if let first = frames.first, let rgb = first.rgb {
            let off = difference(rgb, stampedPreview)
            if first.modeID != 15 || rgb.count != large.rgbBytes || off > 12 {
                problems.append(String(format: "送出去的第一張是模式 %d、%d 位元組，和預覽平均差 %.1f", first.modeID, rgb.count, off))
            }
            details.append(String(format: "發射：送出 %d 張都是 192×144，第一張解回來和預覽平均差 %.1f／255", frames.count, off))
        } else {
            problems.append("模式 15 送出去的畫面一張都解不回來")
        }
        if frames.contains(where: { $0.modeID != 15 || $0.rgb?.count != large.rgbBytes }) { problems.append("送出去的幀裡有不是模式 15 的") }
        // 換回模式 11：預覽變回 96×72，字也照 96×72 重新印
        settings.txModeID = 11
        if !Demo.wait(timeout: 5, until: { bytes(of: model.sourcePreview)?.count == NBTV.rgbBytes }) { problems.append("換回模式 11 之後預覽沒有變回 96×72") }
        if model.txPictureSize != .standard { problems.append("換回模式 11 之後送出的大小是 \(model.txPictureSize.text)") }
        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
    }

    /// 真正以 --mcp 啟動第二個行程，連到這次測試專用的本機端點，不使用日常接收紀錄。
    private static func testReceiveMCP(_ coffee: Data) {
        let label = "MCP 本機唯讀收圖"
        let testID = UUID()
        let settings = AppSettings(store: nil)
        let model = AppModel(settings: settings, live: false)
        model.mcp.start(settings: settings, instance: ReceiveMCP.testInstance(testID))
        defer { model.mcp.stop() }
        typealias Object = MCPClient.Object
        func check(_ ok: Bool, _ reason: String) throws {
            if !ok { throw MCPClient.Failure(reason) }
        }
        do {
            try check(!model.mcp.running && !settings.mcpImages && !settings.mcpCallsigns && settings.mcpNotify, "初始權限")
            settings.mcpEnabled = true
            try check(model.mcp.running, "無法啟動")
            let client = try MCPClient(testID: testID)
            let tools = try client.request("tools/list")["tools"] as? [Object] ?? []
            try check(Set(tools.compactMap { $0["name"] as? String }) ==
                      ["get_receiver_status", "list_received_images", "get_image"], "工具清單")
            for uri in [MCPClient.recent, MCPClient.updates] {
                _ = try client.request("resources/subscribe", ["uri": uri])
            }
            try check(model.mcp.clients == 1 && model.mcp.subscribers == 1, "應只有一名訂閱者")
            func images(_ cursor: String = "") throws -> [Object] {
                let result = try client.metadata("list_received_images", ["after_cursor": cursor])
                guard let rows = result["images"] as? [Object] else { throw MCPClient.Failure("缺少清單") }
                return rows
            }
            func denied(_ id: String) throws -> Bool {
                try client.tool("get_image", ["image_id": id])["isError"] as? Bool == true
            }
            model.mcp.sendTest()
            try client.waitForUpdate(MCPClient.recent)
            let test = try images().first
            try check(model.history.isEmpty && test?["test"] as? Bool == true, "測試圖或本機紀錄")
            let testImageID = test?["image_id"] as? String ?? ""
            try check(try denied(testImageID), "未授權就取到測試圖")
            let tx = CoreTransmitter()
            tx.setCallsign("N0CALL")
            guard tx.setMode(10), tx.setHQGroups(4), let mode = Modes.find(10),
                  let rgb = Demo.enlarge(coffee, to: mode.pictureSize), let encoded = tx.encode(rgb: rgb) else {
                throw MCPClient.Failure("無法建立 HQ 訊號")
            }
            let samples = Demo.silence(seconds: 0.3) + encoded.samples + tx.finish() + Demo.silence(seconds: 0.5)
            var frames = Demo.receive(samples).flatMap(\.frames)
            try check(frames.count == 4 && frames.allSatisfy(\.decoded), "HQ 解碼失敗")
            model.apply(RxUpdate(frames: frames, recording: true))
            try check(try images().count == 1, "錄音的畫面外流")
            let session = UUID()
            for i in frames.indices { frames[i].rxSession = session }
            model.apply(RxUpdate(synced: true, modeID: 10, snrValid: true, snrDb: -2, frames: [frames[0]]))
            try client.waitForUpdate(MCPClient.recent)
            let status = try client.metadata("get_receiver_status")
            guard let row = try images().last, let id = row["image_id"] as? String, let cursor = status["next_cursor"] as? String else {
                throw MCPClient.Failure("無法取得新圖識別碼")
            }
            try check(row["callsign"] == nil && row["hq_received"] as? Int == 1 && status["mode"] as? Int == 10, "呼號或進度")
            settings.mcpImages = true
            settings.mcpCallsigns = true
            try check(try denied(id), "先前未授權的畫面可讀")
            model.apply(RxUpdate(frames: Array(frames.dropFirst())))
            try client.waitForUpdate(MCPClient.updates)
            let changed = try images(cursor)
            try check(changed.count == 1 && changed.first?["image_id"] as? String == id &&
                      changed.first?["event"] as? String == "image.updated" && changed.first?["hq_received"] as? Int == 4 &&
                      changed.first?["callsign"] as? String == "N0CALL" && !client.pending.contains(MCPClient.recent), "HQ 重複或漏掉更新")
            let data = try client.image(id)
            guard let png = NSBitmapImageRep(data: data) else { throw MCPClient.Failure("PNG 無法讀取") }
            try check(png.pixelsWide == 288 && png.pixelsHigh == 216, "圖片大小")
            settings.mcpImages = false
            settings.mcpCallsigns = false
            try check(try denied(id), "撤銷圖片未生效")
            try check(try images().last?["callsign"] == nil, "撤銷呼號未生效")
            model.clearRecent(Set(model.history.map(\.id)))
            try check(try images().count == 1, "已清除的真實圖片仍可見")
            _ = try client.request("resources/unsubscribe", ["uri": MCPClient.recent])
            _ = try client.request("resources/unsubscribe", ["uri": MCPClient.updates])
            try check(model.mcp.subscribers == 0, "取消訂閱失敗")
            settings.mcpEnabled = false
            try check(!model.mcp.running, "服務未結束")
            report(label, true, "stdio、測試圖、錄音隔離、HQ 四組一張、PNG、權限撤銷、清除與取消訂閱")
        } catch { report(label, false, String(describing: error)) }
    }

    private static func testAISetupGuide() {
        let name = "AI 串接小幫手"
        let language = L10n.language
        let board = NSPasteboard.withUniqueName()
        defer {
            board.releaseGlobally()
            L10n.use(language)
        }
        let sample = AISetupPrompt(claudePort: 18767, httpPort: 18765, days: 365)
        let fallback = AISetupPrompt(claudePort: 0, httpPort: -1, days: 1)
        for locale in L10n.languages {
            L10n.use(locale)
            var titles = Set<String>()
            for topic in AISetupPrompt.topics {
                let text = sample.text(topic)
                let title = AISetupPrompt.title(topic)
                guard !title.isEmpty, titles.insert(title).inserted, !AISetupPrompt.hint(topic).isEmpty,
                      text.contains("macOS"), !text.contains("{"), !text.contains("}"),
                      !text.contains("/Users/"), !text.contains("mcpServers"),
                      AISetupPrompt.copy(text, to: board), board.string(forType: .string) == text else {
                    return report(name, false, "\(locale) / \(topic)")
                }
            }
            let fixed = sample.text(Int32(NBTV_AI_CLAUDE_FIXED))
            let local = sample.text(Int32(NBTV_AI_LOCAL))
            let http = sample.text(Int32(NBTV_AI_HTTP))
            let muse = sample.text(Int32(NBTV_AI_MUSE))
            let defaults = fallback.text(Int32(NBTV_AI_TROUBLESHOOT))
            guard fixed.contains("127.0.0.1:18767"), !fixed.contains("18765"), fixed.contains("365"),
                  fixed.contains(".cfargotunnel.com"), fixed.contains("/mcp"),
                  http.contains("127.0.0.1:18765/mcp"), !http.contains("18767"),
                  local.contains("--mcp"), local.contains("nbeetv://rx/recent"),
                  !muse.contains("127.0.0.1"), muse.contains("404"),
                  defaults.contains(String(ReceiveMCP.defaultHTTPPort)),
                  defaults.contains(String(ReceiveMCP.defaultClaudePort)),
                  fallback.text(Int32(NBTV_AI_CLAUDE_TRIAL)).contains("90"),
                  sample.text(-1).isEmpty, sample.text(Int32(NBTV_AI_GUIDE_COUNT)).isEmpty else {
                return report(name, false, locale)
            }
        }
        report(name, true, "七種用途、五種語言、連接埠、授權天數與獨立剪貼簿")
    }

    /// 只使用隔離的本機服務、暫存設定和測試色條，不連代理或讀寫系統剪貼簿。
    private static func testClaudeEndpoint() {
        let origin = "https://radio.example.org"
        func accepts(_ step: ClaudeEndpointCheck.Step, _ status: Int, _ json: [String: Any] = [:],
                     challenge: String = "") -> Bool {
            guard let url = URL(string: origin + step.rawValue),
                  let response = HTTPURLResponse(url: url, statusCode: status, httpVersion: "HTTP/1.1",
                                                 headerFields: ["WWW-Authenticate": challenge]),
                  let body = try? JSONSerialization.data(withJSONObject: json) else { return false }
            return step.accepts(origin: origin, response: response, data: body)
        }
        let challenge = "Bearer resource_metadata=\"" + origin + "/.well-known/oauth-protected-resource/mcp\""
        let resource: [String: Any] = ["resource": origin + "/mcp", "authorization_servers": [origin]]
        var issuer: [String: Any] = ["issuer": origin, "authorization_endpoint": origin + "/authorize",
                                     "registration_endpoint": origin + "/register", "token_endpoint": origin + "/token",
                                     "code_challenge_methods_supported": ["S256"]]
        let ok = accepts(.mcp, 401, challenge: challenge) && !accepts(.mcp, 401) &&
            !accepts(.mcp, 200, challenge: challenge) && !accepts(.mcp, 302, challenge: challenge) &&
            accepts(.resource, 200, resource) && !accepts(.resource, 502, resource) &&
            !accepts(.resource, 200, ["resource": origin + "/mcp", "authorization_servers": ["https://other.example"]]) &&
            accepts(.issuer, 200, issuer)
        issuer["token_endpoint"] = "https://other.example/token"
        report("MCP Claude 公開網址檢查", ok && !accepts(.issuer, 200, issuer),
               "離線驗證 401、OAuth 探索文件、重新導向、代理錯誤及錯誤網域")
    }

    private static func testClaudeFixedRoute() {
        let suite = "tw.hf-nbtv.dev.route." + UUID().uuidString
        let label = "MCP Claude 固定網址"
        guard let defaults = UserDefaults(suiteName: suite) else { return report(label, false) }
        defer { defaults.removePersistentDomain(forName: suite) }
        let store = ClaudeFixedStore(defaults: defaults, service: suite)
        let settings = AppSettings(store: defaults)
        guard settings.mcpClaudeDays == 90, AppSettings.claudeDayOptions == [7, 30, 90, 365] else {
            return report(label, false, "授權期限選項或預設值")
        }
        guard settings.mcpClaudeCacheMinutes == 10, AppSettings.claudeCacheMinuteOptions == [10, 30, 60, 360, 720, 1440] else {
            return report(label, false, "收圖範圍選項或預設值")
        }
        for days in AppSettings.claudeDayOptions {
            settings.mcpClaudeDays = days
            guard AppSettings(store: defaults).mcpClaudeDays == days else { return report(label, false, "未保存授權期限") }
        }
        for minutes in AppSettings.claudeCacheMinuteOptions {
            settings.mcpClaudeCacheMinutes = minutes
            let restored = AppSettings(store: defaults)
            guard restored.mcpClaudeCacheMinutes == minutes, restored.mcpClaudeDays == 365 else {
                return report(label, false, "收圖範圍未獨立保存")
            }
        }
        defaults.set(180, forKey: "mcpClaudeDays")
        let restored = AppSettings(store: defaults)
        guard restored.mcpClaudeDays == 90, restored.mcpClaudeCacheMinutes == 1440 else {
            return report(label, false, "無效授權期限")
        }
        for invalid in [-1, 15, 1441] {
            defaults.set(invalid, forKey: "mcpClaudeCacheMinutes")
            guard AppSettings(store: defaults).mcpClaudeCacheMinutes == 10 else { return report(label, false, "無效收圖範圍") }
        }
        let url = "https://radio.example.com/mcp"
        let port = 8767
        guard store.route == nil, let fixed = ClaudeFixedStore.Route(endpoint: url, port: port),
              ClaudeFixedStore.Route(endpoint: "https://test.trycloudflare.com/mcp", port: port) == nil,
              ClaudeFixedStore.Route(endpoint: url + "?invalid", port: port) == nil,
              ClaudeFixedStore.Route(endpoint: url, port: 0) == nil else { return report(label, false) }
        store.remember(fixed)
        let ok = store.route?.origin == "https://radio.example.com" && store.route?.port == port &&
                 store.route?.ticket == nil
        report(label, ok, "預設關閉、固定網域與連接埠、排除臨時網址、授權期限與 10 分鐘至 24 小時收圖範圍獨立保存")
    }

    private static func testReceiveMCPHTTP() {
        let label = "MCP Streamable HTTP"
        let settings = AppSettings(store: nil), mcp = ReceiveMCP()
        let id = UUID()
        settings.mcpClaudeCacheMinutes = 1440
        mcp.start(settings: settings, instance: ReceiveMCP.testInstance(id))
        defer { mcp.stop() }
        typealias Object = MCPClient.Object
        func check(_ ok: Bool, _ reason: String) throws {
            if !ok { throw MCPClient.Failure(reason) }
        }
        do {
            settings.mcpEnabled = true
            settings.mcpImages = true
            try check(mcp.running && mcp.httpPort == 0 && mcp.httpToken == nil, "初始狀態")
            for _ in 0..<10 where mcp.httpPort == 0 { mcp.startHTTP(port: Int.random(in: 49152...65535)) }
            guard let url = mcp.httpURL.flatMap(URL.init(string:)), let token = mcp.httpToken, token.count == 64,
                  url.host == "127.0.0.1" && url.path == "/mcp" else { throw MCPClient.Failure("無法啟動 HTTP") }
            for _ in 0..<10 where mcp.claudePort == 0 { mcp.startClaude(port: Int.random(in: 49152...65535)) }
            let claudePort = mcp.claudePort
            try check(claudePort != 0 && mcp.claudeURL == nil, "無法啟動本機 Claude 測試服務")
            let config = URLSessionConfiguration.ephemeral
            config.connectionProxyDictionary = [:]
            config.urlCredentialStorage = nil
            config.urlCache = nil
            let session = URLSession(configuration: config)
            defer { session.invalidateAndCancel() }
            func post(_ key: String?, _ name: String, _ args: Object = [:], expect: Int = 200, origin: String? = nil) throws -> Object {
                var request = URLRequest(url: url, timeoutInterval: 4)
                request.httpMethod = "POST"
                request.setValue("application/json", forHTTPHeaderField: "Content-Type")
                request.setValue("application/json, text/event-stream", forHTTPHeaderField: "Accept")
                request.setValue("2025-11-25", forHTTPHeaderField: "MCP-Protocol-Version")
                if let key { request.setValue("Bearer " + key, forHTTPHeaderField: "Authorization") }
                if let origin { request.setValue(origin, forHTTPHeaderField: "Origin") }
                let params: Object = ["name": name, "arguments": args]
                let rpc: Object = ["jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": params]
                request.httpBody = try JSONSerialization.data(withJSONObject: rpc)
                final class Reply: @unchecked Sendable {
                    let ready = DispatchSemaphore(value: 0)
                    var status = 0, data = Data()
                }
                let reply = Reply()
                session.dataTask(with: request) { data, response, _ in
                    reply.status = (response as? HTTPURLResponse)?.statusCode ?? 0
                    reply.data = data ?? Data()
                    reply.ready.signal()
                }.resume()
                try check(reply.ready.wait(timeout: .now() + 6) == .success, "HTTP 逾時")
                try check(reply.status == expect, "HTTP \(reply.status)，預期 \(expect)")
                if expect != 200 { return [:] }
                guard let result = (try JSONSerialization.jsonObject(with: reply.data) as? Object)?["result"] as? Object
                else { throw MCPClient.Failure("缺少 MCP 結果") }
                return result
            }
            let status = "get_receiver_status", list = "list_received_images"
            _ = try post(nil, status, expect: 401)
            _ = try post(token, status, expect: 403, origin: "https://invalid.example")
            let initial = try post(token, status)["structuredContent"] as? Object
            guard let cursor = initial?["next_cursor"] as? String, initial?["cache_seconds"] as? Int == 600,
                  initial?["notifications_enabled"] as? Bool == false else { throw MCPClient.Failure("輪詢狀態") }
            for _ in 0..<70 { mcp.sendTest() }
            let page = try post(token, list, ["after_cursor": cursor])["structuredContent"] as? Object
            guard let rows = page?["images"] as? [Object], rows.count == 64, let imageID = rows.first?["image_id"] as? String,
                  let next = page?["next_cursor"] as? String, page?["has_more"] as? Bool == true,
                  page?["truncated"] as? Bool == false else { throw MCPClient.Failure("清單第一頁") }
            let tail = try post(token, list, ["after_cursor": next])["structuredContent"] as? Object
            try check((tail?["images"] as? [Object])?.count == 6 && tail?["has_more"] as? Bool == false, "清單第二頁")
            let stdio = try MCPClient(testID: id)
            try check(try stdio.metadata(status)["cache_seconds"] as? Int == 600, "Claude 收圖範圍影響 stdio")
            settings.mcpClaudeCacheMinutes = 10
            try check(mcp.claudePort == claudePort && mcp.httpToken == token, "變更 Claude 收圖範圍影響服務")
            let image = try post(token, "get_image", ["image_id": imageID])
            let b64 = (image["content"] as? [Object])?.first?["data"] as? String
            try check(try stdio.image(imageID).base64EncodedString() == b64, "HTTP 與 stdio 圖片不一致")
            let board = NSPasteboard.withUniqueName()
            defer { board.releaseGlobally() }
            try check(mcp.copyHTTPToken(to: board) && board.string(forType: .string) == token, "複製權杖")
            guard mcp.rotateHTTPToken(), let rotated = mcp.httpToken, rotated != token,
                  board.string(forType: .string) == nil else { throw MCPClient.Failure("更換權杖或剪貼簿清除") }
            _ = try post(token, status, expect: 401)
            settings.mcpImages = false
            try check(try post(rotated, "get_image", ["image_id": imageID])["isError"] as? Bool == true, "撤銷讀圖權限")
            mcp.stopHTTP()
            try check(mcp.httpToken == nil && mcp.httpPort == 0, "未停止 HTTP")
            try check(try stdio.metadata(status)["count"] as? Int == 70, "停止 HTTP 影響 stdio")
            settings.mcpEnabled = false
            try check(!mcp.running, "服務未結束")
            report(label, true, "Bearer、Origin、70 張分頁、雙介面 PNG、權杖更換、撤銷與獨立停用")
        } catch { report(label, false, String(describing: error)) }
    }

    /// 合併最近幾幀：同一張畫面在很弱的訊號下連續送 6 張。打開合併之後，後面幾張要比不合併的接近原圖；
    /// 第一張前面沒有東西可以合，兩者一模一樣。雜訊是固定種子的亂數，每次的結果相同。
    private static func testMergeFrames(_ image: Data) {
        var checkedAppReceiver = false
        for mode in Modes.all {
            guard let modelID = LearnedModel.id(modeID: mode.id),
                  MergeWeights.covers(modelID: modelID) else {
                report("合併最近幾幀（\(mode.label)）", nil, "這個模式的模型沒有配合併用的權重")
                continue
            }
            guard let targetImage = mode.largePicture ? Demo.enlarge(image, to: mode.pictureSize) : image else {
                report("合併最近幾幀（\(mode.label)）", false, "測試圖放大失敗")
                return
            }
            let tx = CoreTransmitter()
            tx.setMode(mode.id)
            tx.setCallsign("n0call")
            var signal: [Float] = []
            for _ in 0..<6 {
                guard let frame = tx.encode(rgb: targetImage) else {
                    report("合併最近幾幀（\(mode.label)）", false, "編碼失敗")
                    return
                }
                signal += frame.samples
            }
            signal += tx.finish()
            // 白雜訊：訊雜比 3 dB（訊號的平均功率 ÷ 3 kHz 頻寬內的雜訊功率）
            let power = signal.reduce(0.0) { $0 + Double($1) * Double($1) } / Double(max(signal.count, 1))
            let sigma = (power / pow(10.0, 0.3) * (Double(NBTV.sampleRate) / 2) / 3000).squareRoot()
            var audio = Demo.silence(seconds: 0.3) + signal + Demo.silence(seconds: 0.5)
            var state: UInt64 = 0x9E37_79B9_7F4A_7C15
            func uniform() -> Double {
                state ^= state << 13
                state ^= state >> 7
                state ^= state << 17
                return (Double(state >> 11) + 0.5) / 9_007_199_254_740_992.0
            }
            for i in audio.indices {
                audio[i] += Float(sigma * (-2 * log(uniform())).squareRoot() * cos(2 * Double.pi * uniform()))
            }
            func pictures(merging: Bool) -> [Data] {
                let receiver = CoreReceiver()
                receiver.setMerging(merging)
                return Demo.receive(audio, receiver: receiver).flatMap(\.frames).filter { $0.decoded && $0.modeID == mode.id }.compactMap(\.rgb)
            }
            let plain = pictures(merging: false), merged = pictures(merging: true)
            guard plain.count == 6, merged.count == 6 else {
                report("合併最近幾幀（\(mode.label)）", false, "收到 \(plain.count)／\(merged.count) 張，應該各 6 張")
                continue
            }
            let before = plain[3...].map { difference($0, targetImage) }.reduce(0, +) / 3
            let after = merged[3...].map { difference($0, targetImage) }.reduce(0, +) / 3
            report("合併最近幾幀（\(mode.label)）", plain[0] == merged[0] && after < before,
                   String(format: "訊雜比 3 dB、同一張畫面：第 4–6 張和原圖平均差 %.1f／255，不合併是 %.1f", after, before))
            // app 接收用的接收機固定開著合併（設定裡已經沒有這個選項）：解出來的要和打開合併的一模一樣，而且和沒有合併的不同
            if !checkedAppReceiver {
                checkedAppReceiver = true
                let app = Demo.receive(audio, receiver: RadioEngine.makeReceiver()).flatMap(\.frames)
                    .filter { $0.decoded && $0.modeID == mode.id }.compactMap(\.rgb)
                report("合併最近幾幀：app 的接收機固定開著", app == merged && app != plain,
                       app == merged ? "\(mode.name) 的 6 張和打開合併的逐位元相同" : "和打開合併的結果不同")
            }
        }
    }

    /// 送沒有細節的畫面（全黑、全白）：很暗、過曝或被蓋住的鏡頭拍到的就是這種畫面。
    /// 不論畫面內容是什麼，每一張都要收到，而且是原本的亮度。
    private static func testFlatPictures() {
        var details: [String] = []
        var ok = true
        for mode in Modes.all {
            for level: UInt8 in [0, 255] {
                let picture = Data(repeating: level, count: mode.pictureSize.rgbBytes)
                let tx = CoreTransmitter()
                tx.setMode(mode.id)
                tx.setCallsign("N0CALL")
                var audio = Demo.silence(seconds: 0.3)
                for _ in 0..<2 {
                    guard let frame = tx.encode(rgb: picture) else {
                        report("送全黑、全白的畫面", false, "\(mode.name) 編碼失敗")
                        return
                    }
                    audio += frame.samples
                }
                audio += tx.finish() + Demo.silence(seconds: 0.5)
                let good = Demo.receive(audio).flatMap(\.frames).filter { $0.decoded && $0.headerOK && $0.rgb != nil && $0.hqGroups == $0.hqReceived }
                // 收到的畫面要是原本的亮度：平均每個數值差不到 12／255
                let error = good.compactMap(\.rgb).map { rgb in
                    rgb.reduce(0.0) { $0 + abs(Double($1) - Double(level)) } / Double(max(rgb.count, 1))
                }.max() ?? 255
                if good.count != 2 || error >= 12 { ok = false }
                details.append("\(mode.name) \(level == 0 ? "全黑" : "全白") \(good.count)/2" + (good.isEmpty ? "" : String(format: "（差 %.1f）", error)))
            }
        }
        report("送全黑、全白的畫面", ok, details.joined(separator: "、"))
    }

    /// 除錯紀錄（設定了 debugTapDirectory 才測）：從 BlackHole 收兩秒（只收不放），檢查音訊檔與紀錄檔有沒有寫出來。
    private static func testDebugTap() {
        guard let directory = DebugTap.directory,
              let device = AudioDevices.inputs().first(where: { $0.name.contains("BlackHole") }) else {
            report("除錯紀錄", nil, "找不到 BlackHole 虛擬音效卡")
            return
        }
        let engine = RadioEngine()
        do {
            try engine.startReceiving(deviceID: device.id)
        } catch {
            report("除錯紀錄", false, error.localizedDescription)
            return
        }
        _ = Demo.wait(timeout: 2) { false }
        engine.stopReceiving()
        _ = Demo.wait(timeout: 0.5) { false }
        let names = (try? FileManager.default.contentsOfDirectory(atPath: directory.path)) ?? []
        func size(_ name: String) -> Int {
            ((try? FileManager.default.attributesOfItem(atPath: directory.appendingPathComponent(name).path))?[.size] as? NSNumber)?.intValue ?? 0
        }
        let audio = names.filter { $0.contains("-rx-") }.map(size).max() ?? 0
        let log = names.filter { $0.hasSuffix("-log.txt") }.map(size).max() ?? 0
        // 兩秒的 48 kHz 浮點取樣是 384000 位元組；裝置啟動要一點時間，收到一半以上就算有在寫
        report("除錯紀錄", audio > 190_000 && log > 0, "音訊檔 \(audio) 位元組、紀錄檔 \(log) 位元組，在 \(directory.path)")
    }

    // MARK: 存檔

    /// 「儲存圖片」寫出去的檔案內容：96×72 的 PNG，系統的影像解碼器讀回來要和收到的畫面完全相同。
    private static func testExport(_ image: Data) {
        var details: [String] = []
        var ok = true
        for mode in Modes.all.filter({ [11, 14].contains($0.id) }) {
            let tx = CoreTransmitter()
            tx.setMode(mode.id)
            tx.setCallsign("N0CALL/P")
            guard let encoded = tx.encode(rgb: image) else {
                report("存檔的內容", false, "編碼失敗")
                return
            }
            let audio = Demo.silence(seconds: 0.3) + encoded.samples + tx.finish() + Demo.silence(seconds: 0.5)
            guard let frame = Demo.receive(audio).flatMap(\.frames).first(where: { $0.decoded }), let rgb = frame.rgb,
                  let picture = NBTV.image(fromRGB: rgb) else {
                report("存檔的內容", false, "\(mode.name) 沒有收到畫面")
                return
            }
            let received = AppModel.ReceivedFrame(image: picture, modeID: frame.modeID, callsign: frame.callsign, sequence: frame.sequence,
                                                  time: Date(timeIntervalSince1970: 1_800_000_000), snrDb: frame.snrDb)
            guard let file = AppModel.exportFile(for: received) else {
                report("存檔的內容", false, "\(mode.name) 產生不出檔案")
                return
            }
            // 用系統的影像解碼器（ImageIO）讀回來，縮放成同樣的 96×72 RGB 後和收到的畫面比
            var difference = -1.0
            var size = ""
            if let source = CGImageSourceCreateWithData(file.data as CFData, nil), let decoded = CGImageSourceCreateImageAtIndex(source, 0, nil),
               let back = FrameScaler.scale(decoded, mode: .fill) {
                size = "\(decoded.width)×\(decoded.height)"
                var total = 0
                for (a, b) in zip(back, rgb) { total += abs(Int(a) - Int(b)) }
                difference = Double(total) / Double(rgb.count)
            }
            let nameOK = file.name.hasPrefix("NBTV-N0CALL-P-") && file.name.hasSuffix(".png")   // 呼號裡的斜線不能出現在檔名裡
            ok = ok && nameOK && size == "96×72" && difference == 0
            details.append(String(format: "%@ → %@（%d 位元組，系統解出 %@，與收到的畫面平均差 %.2f／255）", mode.name, file.name, file.data.count,
                                  size.isEmpty ? "失敗" : size, difference))
        }
        report("存檔的內容", ok && !details.isEmpty, details.joined(separator: "；"))
    }

    // MARK: 停止時的尾巴

    /// 按停止時如果下一張已經編好（或已經排進佇列又拿掉），發射機的重取樣濾波器已經走到那一張的結尾，
    /// 直接 nbtv_tx_finish 拿到的是那一張的尾巴。AppModel 會先用 nbtv_tx_discard_last 取消那一張。
    /// 這裡對著「只編一張就 finish」的結果驗證：取消之後的尾巴逐取樣相同、幀序號接得上，接起來的音訊解得出來。
    private static func testDroppedFrameTail(_ image: Data, _ other: Data) {
        let name = "停止時不送下一張的尾巴"
        func transmitter(_ modeID: Int) -> CoreTransmitter {
            let tx = CoreTransmitter()
            tx.setMode(modeID)
            tx.setCallsign("N0CALL")
            return tx
        }
        var details: [String] = []
        var ok = true
        for modeID in [12, 14] where Modes.find(modeID) != nil {  // 一個小的模型、一個大的
            let reference = transmitter(modeID)
            let tx = transmitter(modeID)
            guard let alone = reference.encode(rgb: image), let sent = tx.encode(rgb: image), let dropped = tx.encode(rgb: other) else {
                report(name, false, "編碼失敗")
                return
            }
            let trueTail = reference.finish()   // 只送這一張時的尾巴
            let discarded = tx.discardLast()    // 取消已經編好的下一張
            let again = tx.discardLast()        // 只能取消一次
            let tail = tx.finish()
            // 取消之後再編一張：幀序號接在送出去的那一張後面
            let next = tx.encode(rgb: other)
            let frames = Demo.receive(Demo.silence(seconds: 0.3) + sent.samples + tail + Demo.silence(seconds: 0.5)).flatMap(\.frames)
            let decoded = frames.count == 1 && frames[0].decoded && frames[0].callsign == "N0CALL"
            ok = ok && alone.samples == sent.samples && discarded && !again && !trueTail.isEmpty && tail == trueTail
                && dropped.sequence == sent.sequence + 1 && next?.sequence == dropped.sequence && decoded
            details.append(String(format: "%@：尾巴 %d 個取樣，取消下一張之後%@，收到 %d 張",
                                  Modes.find(modeID)?.name ?? "", trueTail.count, tail == trueTail ? "與只送一張時完全相同" : "不同", frames.count))
        }
        report(name, ok && !details.isEmpty, details.joined(separator: "；"))
    }

    // MARK: 取樣率轉換

    /// 模擬 44.1 kHz 的音訊裝置：48 kHz 的訊號先轉成 44.1 kHz，再像輸入裝置那樣每 20 ms 一段轉回 48 kHz 給接收機。
    private static func testResampler(_ image: Data) {
        guard let mode = Modes.find(12), let down = StreamResampler(from: 48000, to: 44100),
              let up = StreamResampler(from: 44100, to: 48000) else {
            report("取樣率轉換", false, "無法建立轉換器")
            return
        }
        let tx = CoreTransmitter()
        tx.setMode(mode.id)
        tx.setCallsign("N0CALL")
        var audio = Demo.silence(seconds: 0.3)
        for _ in 0..<2 { audio += tx.encode(rgb: image)?.samples ?? [] }
        audio += tx.finish() + Demo.silence(seconds: 0.6)
        let device = down.process(audio)
        let receiver = CoreReceiver()
        var frames: [DecodedFrame] = []
        var produced = 0
        let chunk = 882  // 44.1 kHz 的 20 ms
        var position = 0
        while position < device.count {
            let end = min(position + chunk, device.count)
            let block = up.process(Array(device[position..<end]))
            produced += block.count
            receiver.push(block)
            while let frame = receiver.pollFrame() { frames.append(frame) }
            position = end
        }
        let good = frames.filter { $0.decoded && $0.callsign == "N0CALL" }
        report("取樣率轉換（48 k → 44.1 k → 48 k，分段）", good.count == 2,
               String(format: "收到 %d/2 張，%d 個取樣轉成 %d 個再轉回 %d 個", good.count, audio.count, device.count, produced))
    }

    // MARK: 鏡頭

    /// 平常只有在已經取得相機權限時才測，不主動跳出權限對話框；ask 為 true（--ask-camera）時，
    /// 還沒決定過權限的話會向系統要求，等使用者回答（最多一分鐘）。
    /// savePath（--save-camera-frame）：把取到的那一格（縮成 96×72）存成 PPM，方便拿同一格餵給命令列工具。
    private static func testCamera(ask: Bool, savePath: String?) {
        var status = AVCaptureDevice.authorizationStatus(for: .video)
        let cameras = CameraSource.devices()
        if status == .notDetermined, ask {
            var answered = false
            AVCaptureDevice.requestAccess(for: .video) { _ in answered = true }
            print("[selftest] 等使用者回答相機權限的詢問……")
            _ = Demo.wait(timeout: 60) { answered }
            status = AVCaptureDevice.authorizationStatus(for: .video)
        }
        guard status == .authorized else {
            report("鏡頭", nil, "找到 \(cameras.count) 個鏡頭；相機權限狀態 \(status.rawValue)（尚未授權），沒有實際擷取")
            return
        }
        let box = LatestFrameBox()
        let camera = CameraSource()
        camera.onFrame = { box.set($0) }
        var failure: String?
        var started = false
        camera.start(deviceID: "") { error in
            failure = error
            started = true
        }
        _ = Demo.wait(timeout: 5) { started }
        var ok = failure == nil && Demo.wait(timeout: 6) { box.get().buffer != nil }
        // 鏡頭剛開的頭幾格通常偏暗（自動曝光還沒穩定），等一下再取
        if ok { _ = Demo.wait(timeout: 1.5) { false } }
        var detail = failure ?? "沒有收到畫面"
        let buffer = box.get().buffer
        camera.stop()
        if ok, let buffer, let frame = FrameScaler.scale(buffer, mode: .fill) {
            // 亮度的平均與標準差（0–255）。標準差只有個位數的畫面（很暗、過曝、對著白牆）幾乎沒有細節。
            var sum = 0.0, squares = 0.0
            let pixels = frame.rgb.count / 3
            frame.rgb.withUnsafeBytes { raw in
                let p = raw.bindMemory(to: UInt8.self)
                for i in 0..<pixels {
                    let y = 0.299 * Double(p[3 * i]) + 0.587 * Double(p[3 * i + 1]) + 0.114 * Double(p[3 * i + 2])
                    sum += y
                    squares += y * y
                }
            }
            let mean = sum / Double(max(pixels, 1))
            let deviation = (squares / Double(max(pixels, 1)) - mean * mean).squareRoot()
            detail = String(format: "來源 %d×%d → 96×72，亮度平均 %.0f、標準差 %.1f", Int(frame.sourceSize.width), Int(frame.sourceSize.height),
                            mean, deviation)
            if let savePath {
                var file = Data("P6\n\(NBTV.imageWidth) \(NBTV.imageHeight)\n255\n".utf8)
                file.append(frame.rgb)
                let saved = (try? file.write(to: URL(fileURLWithPath: savePath))) != nil
                detail += saved ? "，已存成 \(savePath)" : "，存不進 \(savePath)"
            }
            // 拿鏡頭拍到的這一格實際收發一次（不經音訊裝置）：每個模式各送兩張
            var results: [String] = []
            for mode in Modes.all {
                let tx = CoreTransmitter()
                tx.setMode(mode.id)
                tx.setCallsign("N0CALL")
                var audio = Demo.silence(seconds: 0.3)
                var encoded = 0
                for _ in 0..<2 {
                    if let sent = tx.encode(rgb: Demo.enlarge(frame.rgb, to: mode.pictureSize) ?? frame.rgb) {
                        audio += sent.samples
                        encoded += 1
                    }
                }
                audio += tx.finish() + Demo.silence(seconds: 0.5)
                let good = Demo.receive(audio).flatMap(\.frames).filter { $0.decoded && $0.headerOK && $0.rgb != nil }
                if encoded != 2 || good.filter({ $0.hqReceived == $0.hqGroups }).count != 2 { ok = false }
                results.append("\(mode.name) \(good.count)/2")
            }
            detail += "；用這一格收發：" + results.joined(separator: "、")
        }
        report("鏡頭（\(AVCaptureDevice.default(for: .video)?.localizedName ?? "預設")）", ok, detail)
    }

    // MARK: 2. 影片檔

    private static func testVideoFile(_ image: Data) {
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-\(getpid()).mp4")
        defer { try? FileManager.default.removeItem(at: url) }
        guard let cg = NBTV.image(fromRGB: image), Demo.makeVideo(at: url, from: cg, seconds: 10) else {
            report("影片檔來源", false, "示範影片做不出來")
            return
        }
        let source = VideoFileSource()
        var opened: Bool?
        source.open(url) { opened = $0 }
        guard Demo.wait(timeout: 10, until: { opened != nil }), opened == true else {
            report("影片檔來源", false, "影片無法開啟")
            return
        }
        source.seek(to: 3)
        var frame: ScaledFrame?
        var buffer: CVPixelBuffer?
        let got = Demo.wait(timeout: 10) {
            if let current = source.copyCurrentFrame() {
                buffer = current
                frame = FrameScaler.scale(current, mode: .fill)
            }
            return frame != nil
        }
        if let buffer { testScaler(buffer) }
        var varied = false
        if let frame {
            let bytes = [UInt8](frame.rgb)
            varied = (bytes.max() ?? 0) - (bytes.min() ?? 0) > 40
        }
        report("影片檔來源", got && varied && frame?.sourceSize == CGSize(width: 1920, height: 1080),
               String(format: "長度 %.1f 秒，位置 %.1f 秒，來源 %d×%d", source.duration, source.position,
                      Int(frame?.sourceSize.width ?? 0), Int(frame?.sourceSize.height ?? 0)))
        source.close()
        testVideoOrientation(cg)
    }

    /// 大的來源畫面會先粗縮再做最後的縮放（FrameScaler.reducedImage）。結果要和整格直接交給 CoreGraphics 的幾乎一樣，而且比較快。
    private static func testScaler(_ buffer: CVPixelBuffer) {
        guard FrameScaler.reducedImage(buffer) != nil else {
            report("來源畫面的縮放", false, "粗縮的路徑沒有啟用")
            return
        }
        var details: [String] = []
        var ok = true
        for (mode, name) in [(ScaleMode.fill, "填滿"), (ScaleMode.fit, "完整")] {
            let rounds = 5
            var began = Date()
            var fast: Data?
            for _ in 0..<rounds { fast = FrameScaler.scale(buffer, mode: mode)?.rgb }
            let fastTime = Date().timeIntervalSince(began) / Double(rounds)
            began = Date()
            var reference: Data?
            // 每次都重新包一張 CGImage，和實際使用時一樣（同一張重複畫的話 CoreGraphics 會用快取，量不到真正的時間）
            for _ in 0..<rounds { reference = FrameScaler.fullImage(buffer).flatMap { FrameScaler.scale($0, mode: mode) } }
            let referenceTime = Date().timeIntervalSince(began) / Double(rounds)
            guard let fast, let reference else {
                report("來源畫面的縮放", false, "縮放失敗")
                return
            }
            var total = 0, worst = 0
            for (a, b) in zip(fast, reference) {
                let difference = abs(Int(a) - Int(b))
                total += difference
                worst = max(worst, difference)
            }
            let mean = Double(total) / Double(fast.count)
            ok = ok && mean < 1.5
            details.append(String(format: "%@：平均差 %.2f／255（最大 %d），%.1f 毫秒（整格直接縮 %.1f 毫秒）", name, mean, worst,
                                  fastTime * 1000, referenceTime * 1000))
        }
        report("來源畫面的縮放（\(CVPixelBufferGetWidth(buffer))×\(CVPixelBufferGetHeight(buffer)) → 96×72）", ok, details.joined(separator: "；"))
    }

    /// 手機直拍的影片：畫面是橫的存進去，另外記載顯示時要轉幾度。做三段各轉 90、180、270 度的影片，
    /// 我們取到的那一格要和 AVFoundation 自己轉正的結果（AVAssetImageGenerator）一樣。
    private static func testVideoOrientation(_ image: CGImage) {
        var details: [String] = []
        var ok = true
        for turns in 1...3 {
            let url = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-\(getpid())-turn\(turns).mp4")
            defer { try? FileManager.default.removeItem(at: url) }
            guard Demo.makeVideo(at: url, from: image, seconds: 2, transform: CGAffineTransform(rotationAngle: CGFloat(turns) * .pi / 2)) else {
                report("影片檔的方向", false, "示範影片做不出來")
                return
            }
            // 標準答案
            let generator = AVAssetImageGenerator(asset: AVURLAsset(url: url))
            generator.appliesPreferredTrackTransform = true
            generator.requestedTimeToleranceBefore = .zero
            generator.requestedTimeToleranceAfter = .zero
            var truth: CGImage?
            var answered = false
            generator.generateCGImagesAsynchronously(forTimes: [NSValue(time: .zero)]) { _, cgImage, _, _, _ in
                truth = cgImage
                answered = true
            }
            _ = Demo.wait(timeout: 10) { answered }
            // 我們的做法
            let source = VideoFileSource()
            var opened: Bool?
            source.open(url) { opened = $0 }
            _ = Demo.wait(timeout: 10) { opened != nil }
            var frame: ScaledFrame?
            var unturned: ScaledFrame?   // 對照：不管方向直接縮
            _ = Demo.wait(timeout: 10) {
                if let buffer = source.copyCurrentFrame() {
                    frame = FrameScaler.scale(buffer, mode: .fit, quarterTurns: source.quarterTurns)
                    unturned = FrameScaler.scale(buffer, mode: .fit)
                }
                return frame != nil
            }
            let detected = source.quarterTurns
            source.close()
            guard let truth, let expected = FrameScaler.scale(truth, mode: .fit), let frame, let unturned else {
                report("影片檔的方向", false, "轉 \(turns * 90) 度的影片取不到畫面")
                return
            }
            func meanDifference(_ rgb: Data) -> Double {
                var total = 0
                for (a, b) in zip(expected, rgb) { total += abs(Int(a) - Int(b)) }
                return Double(total) / Double(expected.count)
            }
            let mean = meanDifference(frame.rgb), ignored = meanDifference(unturned.rgb)
            let sizeOK = frame.sourceSize == CGSize(width: truth.width, height: truth.height)
            ok = ok && detected == turns && source.quarterTurns == 0 && sizeOK && mean < 6 && ignored > 20
            details.append(String(format: "%d 度：%d×%d，與標準答案平均差 %.1f／255（不管方向的話是 %.0f）", turns * 90,
                                  Int(frame.sourceSize.width), Int(frame.sourceSize.height), mean, ignored))
        }
        report("影片檔的方向", ok, details.joined(separator: "；"))
    }

    // MARK: 收到的畫面

    /// 收到的每一張都記著自己的訊雜比（設定打開時標在畫面左上角）；「最近收到」留很多張，滿了丟最舊的。
    private static func testReceivedHistory(_ image: Data) {
        let name = "收到的畫面：各自的訊雜比、保留的張數"
        let tx = CoreTransmitter()
        tx.setMode(12)
        tx.setCallsign("N0CALL")
        var signal: [Float] = []
        for _ in 0..<2 { signal += tx.encode(rgb: image)?.samples ?? [] }
        signal += tx.finish()
        // 兩段不同的訊雜比：收到的兩張要各自記著自己的值
        var frames: [DecodedFrame] = []
        for snr in [18.0, 6.0] {
            let audio = Demo.silence(seconds: 0.4) + signal + Demo.silence(seconds: 0.5)
            let received = Demo.radioChannel(audio, signalPower: Demo.power(signal), snrDb: snr, shiftHz: 0, seed: UInt64(snr))
            frames += Demo.receive(received).flatMap(\.frames).filter { $0.decoded }.prefix(1)
        }
        guard frames.count == 2 else {
            report(name, false, "示範的訊號收到 \(frames.count)/2 張")
            return
        }
        let model = AppModel(settings: AppSettings(store: nil), live: false)
        for frame in frames { model.add(frame, time: Date()) }
        // 最新的排最前面；各自的訊雜比和接收機回報的相同，而且和通道的訊雜比差不多
        var ok = model.history.count == 2 && model.history[0].snrDb == frames[1].snrDb && model.history[1].snrDb == frames[0].snrDb
        ok = ok && abs(frames[0].snrDb - 18) < 2.5 && abs(frames[1].snrDb - 6) < 2.5
        let texts = [12.34, -1.44, -0.04, 9.96, 0].map(AppModel.snrText)
        ok = ok && texts == ["12.3 dB", "−1.4 dB", "0.0 dB", "10.0 dB", "0.0 dB"]
        // 超過上限：留下最新的 historyLimit 張
        let extra = 25
        for _ in 0..<(AppModel.historyLimit + extra - 2) { model.add(frames[0], time: Date()) }
        model.add(frames[1], time: Date())
        ok = ok && model.history.count == AppModel.historyLimit && model.history[0].snrDb == frames[1].snrDb
        report(name, ok, String(format: "兩張的訊雜比 %@、%@（通道是 18、6 dB）；最多留 %d 張", AppModel.snrText(frames[0].snrDb),
                                AppModel.snrText(frames[1].snrDb), AppModel.historyLimit))

        // 點選了不是最新的那一張：主畫面顯示它。之後有新的畫面進來，主畫面要換成新的那一張，不能停在原來點選的
        // （沒有解出畫面的幀不算，主畫面不動）。點最新的那一張等於沒有點選。
        var problems: [String] = []
        let older = model.history[3]
        model.select(older)
        if model.displayedFrame?.id != older.id { problems.append("點選之後主畫面不是點的那一張") }
        model.add(DecodedFrame(modeID: 12, decoded: false, modelMissing: false, headerOK: false, callsign: "", sequence: -1,
                               snrDb: 0, offsetHz: 0, rgb: nil), time: Date())
        if model.displayedFrame?.id != older.id { problems.append("沒有解出畫面的幀也讓主畫面換掉了") }
        model.add(frames[0], time: Date())
        if model.displayedFrame?.id != model.history.first?.id || model.selectedID != nil {
            problems.append("有新的畫面進來，主畫面還停在原來點選的那一張")
        }
        if !model.history.contains(where: { $0.id == older.id }) { problems.append("原來點選的那一張不見了") }
        if let newest = model.history.first {
            model.select(newest)
            if model.selectedID != nil { problems.append("點最新的那一張之後沒有回到「跟著最新的」") }
        }
        report("收到的畫面：有新的進來就換成最新的那一張", problems.isEmpty,
               problems.isEmpty ? "點選第 4 張 → 收到新的一張 → 主畫面是新的那一張" : problems.joined(separator: "；"))

        let pending = Set(model.history.map(\.id))
        model.add(frames[1], time: Date())
        let newestID = model.history.first?.id
        model.clearRecent(pending)
        let keptNew = model.history.count == 1 && model.displayedFrame?.id == newestID
        model.setChoosingFrames(true)
        if let only = model.history.first { model.toggleChosenFrame(only) }
        model.clearRecent(Set(model.history.map(\.id)))
        let cleared = model.history.isEmpty && model.displayedFrame == nil && model.selectedID == nil && !model.canClearRecent
            && !model.choosingFrames && model.chosenFrameIDs.isEmpty && !model.canExportVideo
        model.add(frames[0], time: Date())
        report("清除最近收到的圖片", keptNew && cleared && model.canClearRecent && model.displayedFrame?.id != newestID,
               "保留等待確認時收到的新圖、重設主畫面與選取、清除後繼續收圖")
    }

    // MARK: 把一段畫面存成影片

    /// 讀取匯出的音軌並解為單聲道 PCM，檢查 AAC 標記、實際長度與聲音能量。
    /// 檔案讀取失敗回傳 nil；成功讀取的無聲影片傳回 codec == nil。
    private static func readExportedAudio(_ url: URL) -> (codec: FourCharCode?, seconds: Double, power: Double, pcm: [Float])? {
        let asset = AVURLAsset(url: url)
        var result: (codec: FourCharCode?, seconds: Double, power: Double, pcm: [Float])?
        var finished = false
        Task { @MainActor in
            defer { finished = true }
            guard let tracks = try? await asset.loadTracks(withMediaType: .audio) else { return }
            guard let track = tracks.first else { result = (nil, 0, 0, []); return }
            guard tracks.count == 1, let formats = try? await track.load(.formatDescriptions), let format = formats.first,
                  let reader = try? AVAssetReader(asset: asset) else { return }
            let output = AVAssetReaderTrackOutput(track: track, outputSettings: [
                AVFormatIDKey: kAudioFormatLinearPCM, AVNumberOfChannelsKey: 1,
                AVLinearPCMIsFloatKey: true, AVLinearPCMBitDepthKey: 32, AVLinearPCMIsBigEndianKey: false,
                AVLinearPCMIsNonInterleaved: false
            ])
            guard reader.canAdd(output) else { return }
            reader.add(output)
            guard reader.startReading() else { return }
            var sum = 0.0, seconds = 0.0
            var decoded: [Float] = []
            while let buffer = output.copyNextSampleBuffer() {
                guard let block = CMSampleBufferGetDataBuffer(buffer), let description = CMSampleBufferGetFormatDescription(buffer),
                      let pcm = CMAudioFormatDescriptionGetStreamBasicDescription(description)?.pointee,
                      pcm.mChannelsPerFrame == 1, pcm.mSampleRate == Double(ReceivedSpeechWindow.sampleRate) else { return }
                let length = CMBlockBufferGetDataLength(block)
                var samples = [Float](repeating: 0, count: length / MemoryLayout<Float>.size)
                guard !samples.isEmpty, samples.withUnsafeMutableBytes({ dst in
                    dst.count == length && CMBlockBufferCopyDataBytes(block, atOffset: 0, dataLength: length, destination: dst.baseAddress!) == noErr
                }) else { return }
                for sample in samples { sum += Double(sample) * Double(sample) }
                decoded.append(contentsOf: samples)
                seconds += Double(samples.count) / pcm.mSampleRate
            }
            if reader.status == .completed, !decoded.isEmpty {
                result = (CMFormatDescriptionGetMediaSubType(format), seconds, sum / Double(decoded.count), decoded)
            }
        }
        guard Demo.wait(timeout: 20, until: { finished }) else { return nil }
        return result
    }

    /// 讀回一個影片檔：編碼格式（四個字元的代碼）、畫面大小、格率、長度，以及每一格解出來的畫面（每 10×10 取中間那一點，縮回 96×72 的 RGB）。
    /// corner 不是 nil 時，corners 是每一格左上角那麼大的一塊、原尺寸的 RGB（看印在左上角的字用）。
    private static func readVideo(_ url: URL, corner: (width: Int, height: Int)? = nil)
        -> (codec: String, size: CGSize, frameRate: Float, seconds: Double, frames: [Data], corners: [Data])? {
        let asset = AVURLAsset(url: url)
        var loaded: (track: AVAssetTrack, codec: String, size: CGSize, rate: Float, seconds: Double)?
        var finished = false
        Task {
            var result: (track: AVAssetTrack, codec: String, size: CGSize, rate: Float, seconds: Double)?
            if let track = try? await asset.loadTracks(withMediaType: .video).first,
               let formats = try? await track.load(.formatDescriptions), let format = formats.first,
               let size = try? await track.load(.naturalSize), let rate = try? await track.load(.nominalFrameRate),
               let duration = try? await asset.load(.duration) {
                let code = CMFormatDescriptionGetMediaSubType(format)
                let text = String(bytes: [24, 16, 8, 0].map { UInt8((code >> UInt32($0)) & 0xFF) }, encoding: .ascii) ?? "?"
                result = (track, text, size, rate, duration.seconds)
            }
            let value = result
            DispatchQueue.main.async {
                loaded = value
                finished = true
            }
        }
        guard Demo.wait(timeout: 15, until: { finished }), let loaded, let reader = try? AVAssetReader(asset: asset) else { return nil }
        let output = AVAssetReaderTrackOutput(track: loaded.track, outputSettings: [kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_32BGRA])
        guard reader.canAdd(output) else { return nil }
        reader.add(output)
        guard reader.startReading() else { return nil }
        var frames: [Data] = []
        var corners: [Data] = []
        while let sample = output.copyNextSampleBuffer() {
            guard let buffer = CMSampleBufferGetImageBuffer(sample) else { continue }
            CVPixelBufferLockBaseAddress(buffer, .readOnly)
            defer { CVPixelBufferUnlockBaseAddress(buffer, .readOnly) }
            guard let base = CVPixelBufferGetBaseAddress(buffer) else { continue }
            let stride = CVPixelBufferGetBytesPerRow(buffer), scale = SequenceVideo.scale
            guard CVPixelBufferGetWidth(buffer) == SequenceVideo.width, CVPixelBufferGetHeight(buffer) == SequenceVideo.height else { continue }
            let pixels = base.assumingMemoryBound(to: UInt8.self)
            var rgb = Data(count: NBTV.rgbBytes)
            rgb.withUnsafeMutableBytes { raw in
                let dst = raw.bindMemory(to: UInt8.self)
                for y in 0..<NBTV.imageHeight {
                    for x in 0..<NBTV.imageWidth {
                        let source = pixels + (y * scale + scale / 2) * stride + (x * scale + scale / 2) * 4   // BGRA
                        let index = 3 * (y * NBTV.imageWidth + x)
                        dst[index] = source[2]
                        dst[index + 1] = source[1]
                        dst[index + 2] = source[0]
                    }
                }
            }
            frames.append(rgb)
            if let corner {
                var block = Data(capacity: corner.width * corner.height * 3)
                for y in 0..<corner.height {
                    for x in 0..<corner.width {
                        let source = pixels + y * stride + x * 4   // BGRA
                        block.append(contentsOf: [source[2], source[1], source[0]])
                    }
                }
                corners.append(block)
            }
        }
        return (loaded.codec, loaded.size, loaded.rate, loaded.seconds, frames, corners)
    }

    /// 「儲存影片」：哪些畫面算同一段（同一個呼號、空檔不到 10 秒），以及存出來的影片檔。
    /// 影片實際寫出來再讀回：要是 H.264 的 .mp4、每秒 24 格、960×720，每一張顯示的時間和當時收到的間隔一樣，畫面的內容也對。
    private static func testSequenceVideo(_ coffee: Data, _ rocket: Data) {
        let name = "把一段收到的畫面存成影片"
        guard let cat = Demo.testImage("cat"), let mode = Modes.find(12) ?? Modes.all.first else {
            report(name, false, "少了測試圖或模式")
            return
        }
        let pictures = [coffee, rocket, cat]
        let images = pictures.compactMap { NBTV.image(fromRGB: $0) }
        guard images.count == 3 else {
            report(name, false, "測試圖轉不成影像")
            return
        }
        // 七張畫面：同一個呼號接連三張（中間有一次 9.5 秒的空檔）；隔了 10.5 秒再兩張（第二張的標頭沒解出來，不知道呼號）；
        // 緊接著換另一個呼號的兩張。空檔是前一張收完到後一張開始送之間的時間。
        let length = mode.frameSeconds
        let base = Date(timeIntervalSince1970: 1_800_000_000)
        let plan: [(call: String, gap: Double)] = [("N0CALL", 0), ("N0CALL", 0), ("N0CALL", 9.5), ("N0CALL", 10.5), ("", 0), ("W1AW", 0), ("W1AW", 0)]
        var time = base
        var frames: [AppModel.ReceivedFrame] = []
        for (index, item) in plan.enumerated() {
            if index > 0 { time = time.addingTimeInterval(item.gap + length) }
            frames.append(AppModel.ReceivedFrame(image: images[index % 3], modeID: mode.id, callsign: item.call, sequence: index, time: time, snrDb: 10))
        }
        let history = Array(frames.reversed())   // app 裡是新的在前
        var problems: [String] = []
        let expected = [[0, 1, 2], [0, 1, 2], [0, 1, 2], [3, 4], [3, 4], [5, 6], [5, 6]]
        for (index, frame) in frames.enumerated() {
            let got = AppModel.sequence(containing: frame.id, in: history).map { member in frames.firstIndex { $0.id == member.id } ?? -1 }
            if got != expected[index] { problems.append("第 \(index + 1) 張所在的一段是 \(got.map { $0 + 1 })，應該是 \(expected[index].map { $0 + 1 })") }
        }
        if !AppModel.sequence(containing: UUID(), in: history).isEmpty { problems.append("不在清單裡的畫面也找到了一段") }
        let fileName = AppModel.videoFileName(for: Array(frames[3...4]))
        if !fileName.hasPrefix("NBTV-N0CALL-") || !fileName.hasSuffix(".mp4") { problems.append("預設檔名是 \(fileName)") }

        // 把第一段（三張）經過 app 的狀態物件存成影片：主畫面顯示其中一張時，「儲存影片」存的就是這一段
        let model = AppModel(settings: AppSettings(store: nil), live: false)
        model.history = history
        model.select(frames[1])
        let sequence = model.displayedSequence
        if sequence.map(\.id) != frames[0...2].map(\.id) { problems.append("主畫面那一張所在的一段不是前三張") }
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-sequence-\(getpid()).mp4")
        defer { try? FileManager.default.removeItem(at: url) }
        var result: Result<SequenceVideo.Summary, Error>?
        let began = Date()
        model.exportSequence(sequence, to: url) { result = $0 }
        let busy = model.exportingVideo
        guard Demo.wait(timeout: 60, until: { result != nil }), case .success(let summary)? = result else {
            if case .failure(let error)? = result { problems.append("存檔失敗：\(error.localizedDescription)") } else { problems.append("存檔一直沒有結束") }
            report(name, false, problems.joined(separator: "；"))
            return
        }
        if readExportedAudio(url).map({ $0.codec == nil }) != true { problems.append("沒有收過語音的畫面匯出後應只有視訊軌") }
        let spent = Date().timeIntervalSince(began)
        if !busy || model.exportingVideo { problems.append("「儲存中」的狀態不對") }
        if model.notice?.contains(url.lastPathComponent) != true { problems.append("底列沒有寫存成了哪個檔案") }

        // 時間軸：第二張在 length 秒、第三張在 2×length＋9.5 秒開始，最後一張停留 length 秒
        let starts = [0, length, 2 * length + 9.5]
        let first = starts.map { Int(($0 * 24).rounded()) }
        let total = first[2] + max(1, Int((max(1, length) * 24).rounded()))
        if summary.pictures != 3 || summary.videoFrames != total { problems.append("寫了 \(summary.pictures) 張、\(summary.videoFrames) 格，應該是 3 張、\(total) 格") }
        guard let video = readVideo(url) else {
            report(name, false, (problems + ["存出來的影片讀不回來"]).joined(separator: "；"))
            return
        }
        if video.codec != "avc1" { problems.append("影片的編碼是 \(video.codec)，不是 H.264") }
        if video.size != CGSize(width: 960, height: 720) { problems.append("畫面大小是 \(Int(video.size.width))×\(Int(video.size.height))") }
        if abs(video.frameRate - 24) > 0.05 { problems.append(String(format: "格率是每秒 %.2f 格", video.frameRate)) }
        if abs(video.seconds - Double(total) / 24) > 0.05 { problems.append(String(format: "長度是 %.2f 秒，應該是 %.2f 秒", video.seconds, Double(total) / 24)) }
        if video.frames.count != total {
            problems.append("讀回來 \(video.frames.count) 格，應該是 \(total) 格")
        } else {
            // 每一張的第一格、最後一格都要是那一張的畫面（換畫面的那一格不能早也不能晚）
            var worst = 0.0
            for index in 0..<3 {
                let last = (index < 2 ? first[index + 1] : total) - 1
                for frame in [first[index], (first[index] + last) / 2, last] {
                    let error = difference(video.frames[frame], pictures[index])
                    worst = max(worst, error)
                    if error > 8 { problems.append(String(format: "第 %d 格不是第 %d 張的畫面（平均差 %.1f）", frame, index + 1, error)) }
                }
            }
            if problems.isEmpty {
                let size = ((try? FileManager.default.attributesOfItem(atPath: url.path))?[.size] as? NSNumber)?.intValue ?? 0
                report(name, true, String(format: "七張分成 3、2、2 張的三段；第一段存成 H.264 的 .mp4：960×720、每秒 %.0f 格、%d 格（%.2f 秒）、%d KB，"
                                              + "花了 %.1f 秒；每一張的頭、中、尾三格和原圖平均最多差 %.1f／255", video.frameRate, total, video.seconds, size / 1024, spent, worst))
                return
            }
        }
        report(name, false, problems.joined(separator: "；"))
    }

    private static func testVideoSelection(_ coffee: Data, _ rocket: Data) {
        let name = "最近收到：依收圖順序匯出手選畫面"
        guard let cat = Demo.testImage("cat"), let mode = Modes.find(12) else { report(name, false, "缺少測試圖或模式"); return }
        let images = [coffee, rocket, cat]
        let base = Date(timeIntervalSince1970: 1_800_000_000)
        let model = AppModel(settings: AppSettings(store: nil), live: false)
        func receive(_ i: Int, _ seconds: Double, _ modeID: Int = 12, _ groups: Int = 0, _ progress: Int = 0,
                     headerOK: Bool = true, receptionID: UInt64? = nil, into target: AppModel? = nil) {
            let call = i > 1 ? "W1AW" : "N0CALL"
            let id: DecodedFrame.HQIdentity? = groups > 0 ? .init(receptionID: receptionID ?? UInt64(1 + (i >> 4)), pictureNumber: i >> 4, callsign: call) : nil
            let frame = DecodedFrame(modeID: modeID, decoded: true, modelMissing: false, headerOK: headerOK,
                                     callsign: headerOK ? call : "", sequence: headerOK ? i : -1, snrDb: 12, offsetHz: 0,
                                     hqGroups: groups, hqReceived: progress, hqIdentity: id, rgb: images[i % 3])
            (target ?? model).add(frame, time: base.addingTimeInterval(seconds))
        }
        receive(0,0); receive(1,0.1); receive(2,0.4); receive(3,60); receive(4,86400)
        let original = Array(model.history.reversed())
        var problems: [String] = []
        model.setChoosingFrames(true)
        if model.canExportVideo { problems.append("空白選取可匯出") }
        model.chooseAllFrames()
        if model.videoExportCount != 5 { problems.append("全選張數有誤") }
        model.clearChosenFrames()
        for i in [4,0,2,1,1] { model.toggleChosenFrame(original[i]) }
        receive(32,86401,8,2,1)
        if let hq = model.history.first {
            model.toggleChosenFrame(hq)
            receive(33,86500,8,2,2, headerOK: false)
            if model.history.count != 6 || model.history.first?.id != hq.id || model.history.first?.callsign != "W1AW"
                || model.history.first?.sequence != 2 || model.history.first?.hqReceived != 2
                || !model.chosenFrameIDs.contains(hq.id) || model.videoExportCount != 4 {
                problems.append("HQ 更新改變已選畫面")
            }
            model.toggleChosenFrame(hq)
        }
        let skippedPreview = AppModel(settings: AppSettings(store: nil), live: false)
        receive(33,86500,8,2,2, headerOK: false, into: skippedPreview)
        if skippedPreview.history.count != 1 || skippedPreview.history.first?.callsign != "W1AW" || skippedPreview.history.first?.sequence != 2 {
            problems.append("略過首張預覽後，回補組未沿用已驗證的圖號與呼號")
        }
        let firstReception = skippedPreview.history.first?.id
        receive(32,86501,8,2,1, receptionID: 99, into: skippedPreview)
        if skippedPreview.history.count != 2 || skippedPreview.history.first?.id == firstReception {
            problems.append("重設接收機後收到相同呼號與圖號的另一張畫面，應建立新項目")
        }
        let selected = model.videoExportFrames
        if selected.map(\.id) != [0,2,4].map({ original[$0].id }) { problems.append("未依接收順序輸出三張非連續選取") }
        let timeline = AppModel.videoTimeline(for: selected, manualSelection: true)
        let starts = timeline.pictures.map(\.start)
        let hold = mode.pictureSeconds(groups: 1)
        if starts.count != 3 || abs(starts[1] - 0.4) > 0.001 || abs(starts[2] - (0.4 + hold)) > 0.001 {
            problems.append("手選時間軸：\(starts)")
        }
        // 換了一次接收後才收到模式 10 的後段組，推算的開頭可能落在上一張前面，或與它重疊。
        var previous = AppModel.ReceivedFrame(image: original[0].image, modeID: 14, callsign: "W1AW", sequence: 0,
                                             airtimeFactor: 1.8, airStart: base, time: base.addingTimeInterval(1.2), snrDb: 10)
        previous.rxSession = UUID()
        let nextSession = UUID()
        for offset in [-8.0, previous.pictureSeconds / 2] {
            var lateHQ = AppModel.ReceivedFrame(image: original[1].image, modeID: 10, callsign: "W1AW", sequence: 1,
                                                hqGroups: 11, hqReceived: 1, airtimeFactor: 1.8,
                                                airStart: base.addingTimeInterval(offset), time: base.addingTimeInterval(20), snrDb: 10)
            lateHQ.rxSession = nextSession
            let manual = AppModel.videoTimeline(for: [previous, lateHQ], manualSelection: true)
            if manual.pictures.count != 2 || abs(manual.pictures[1].start - previous.pictureSeconds) > 0.001 {
                problems.append("跨接收階段手選兩張，模式 14 應保留 \(previous.pictureSeconds) 秒，實際時間軸 \(manual.pictures.map(\.start))")
            }
            let history = [lateHQ, previous]
            for frame in history where AppModel.sequence(containing: frame.id, in: history).map(\.id) != [frame.id] {
                problems.append("跨接收階段的模式 14 與模式 10 被合進同一自動片段（時間差 \(offset) 秒）")
            }
        }
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selected-\(getpid()).mp4")
        defer { try? FileManager.default.removeItem(at: url) }
        var result: Result<SequenceVideo.Summary, Error>?
        model.exportSequence(selected, to: url, manualSelection: true) { result = $0 }
        if Demo.wait(timeout: 40, until: { result != nil }), case .success(let summary)? = result,
           let video = readVideo(url), summary.pictures == 3, video.codec == "avc1", video.frameRate == 24,
           video.frames.count == summary.videoFrames, summary.seconds < 3 {
            let expected = [coffee, cat, rocket]
            for (i, start) in starts.enumerated() {
                let index = min(video.frames.count - 1, Int((start * 24).rounded()) + 1)
                if difference(video.frames[index], expected[i], rows: 0..<NBTV.imageHeight) > 9 {
                    problems.append("第 \(i+1) 張影像內容不符")
                }
            }
        } else { problems.append("未能讀回三張短片") }
        model.clearChosenFrames()
        model.toggleChosenFrame(original[0])
        if !model.canExportVideo || model.videoExportFrames.map(\.id) != [original[0].id] { problems.append("單選匯出失敗") }
        model.setChoosingFrames(false)
        if !model.chosenFrameIDs.isEmpty || model.videoExportFrames.map(\.id) != model.displayedSequence.map(\.id) { problems.append("取消後未恢復原本自動片段") }
        report(name, problems.isEmpty, problems.isEmpty ? "非連續三張依接收順序寫入 H.264；隔日空檔已省略，HQ 更新仍維持選取" : problems.joined(separator: "；"))
    }

    /// 一張影像左上角 width×height 那一塊的 RGB（由上往下、由左往右）。影像要是 SequenceVideo.frameImage 做出來的那種（BGRA）。
    private static func cornerRGB(of image: CGImage?, width: Int, height: Int) -> Data? {
        guard let image, image.width >= width, image.height >= height, image.bitsPerPixel == 32,
              let data = image.dataProvider?.data as Data? else { return nil }
        var rgb = Data(capacity: width * height * 3)
        for y in 0..<height {
            for x in 0..<width {
                let offset = y * image.bytesPerRow + x * 4   // B、G、R、A
                rgb.append(contentsOf: [data[offset + 2], data[offset + 1], data[offset]])
            }
        }
        return rgb
    }

    /// 兩塊同樣大小（寬 width）的 RGB 在 rect 那個範圍裡平均每個值差多少。
    private static func difference(_ a: Data, _ b: Data, width: Int, in rect: CGRect) -> Double {
        guard a.count == b.count, width > 0, a.count % (width * 3) == 0 else { return 255 }
        let height = a.count / (width * 3)
        let xs = max(0, Int(rect.minX))..<min(width, Int(rect.maxX.rounded(.up)))
        let ys = max(0, Int(rect.minY))..<min(height, Int(rect.maxY.rounded(.up)))
        guard !xs.isEmpty, !ys.isEmpty else { return 255 }
        var total = 0
        for y in ys {
            for index in (3 * (y * width + xs.lowerBound))..<(3 * (y * width + xs.upperBound)) { total += abs(Int(a[index]) - Int(b[index])) }
        }
        return Double(total) / Double(xs.count * ys.count * 3)
    }

    /// 存成影片時「在每一張的左上角印上訊雜比」。影片實際寫出來再讀回：
    ///   * 勾了：每一張的左上角是它自己的訊雜比（和預期的樣子比，而且比「印上別張的訊雜比」像得多），那一塊以外的畫面不受影響
    ///   * 沒勾：左上角就是原來的畫面
    ///   * 存檔對話框裡的核取方塊照設定顯示，按一下就改設定
    private static func testVideoStamp(_ coffee: Data, _ rocket: Data) {
        let name = "存成影片時在每一張的左上角印上訊雜比"
        guard let cat = Demo.testImage("cat") else {
            report(name, false, "少了測試圖或模式")
            return
        }
        let pictures = [coffee, rocket, cat]
        let images = pictures.compactMap { NBTV.image(fromRGB: $0) }
        guard images.count == 3 else {
            report(name, false, "測試圖轉不成影像")
            return
        }
        // 三張各隔一秒收到，訊雜比都不一樣（有一張是負的）
        let levels = [12.3, -4.7, 28.0]
        let rxModes = [9, 10, 12]
        var calendar = Calendar(identifier: .gregorian)
        calendar.timeZone = .current
        guard let base = calendar.date(from: DateComponents(year: 2026, month: 12, day: 31, hour: 23, minute: 59, second: 59)) else {
            report(name, false, "跨年的測試時刻無效")
            return
        }
        var frames = (0..<3).map {
            AppModel.ReceivedFrame(image: images[$0], modeID: rxModes[$0], callsign: "N0CALL", sequence: $0,
                                   time: base.addingTimeInterval(Double($0)), snrDb: levels[$0])
        }
        frames[0].radeV2SnrDb = -3.6
        frames[2].radeV2SnrDb = 0
        var problems: [String] = []
        // 圖片邊界只涵蓋第一個量測 240 個取樣、最後一個 720 個取樣；中間失鎖不計入。
        var history = VoiceSNRHistory()
        history.record(synced: true, snrDb: -6, samples: 0..<960)
        history.record(synced: false, snrDb: 40, samples: 960..<1920)
        history.record(synced: true, snrDb: 6, samples: 1920..<2880)
        history.record(synced: true, snrDb: .nan, samples: 2880..<3840)
        history.record(synced: true, snrDb: .infinity, samples: 3840..<4800)
        history.record(synced: true, snrDb: 20, samples: 4800..<5760, codec: nil)
        if history.average(in: 4800..<5760) != nil || history.average(in: 0..<5760) != 0
            || !history.syncedForMajority(of: 4800..<5760) {
            problems.append("純語音的訊雜比不應出現在分頻圖片上")
        }
        if history.average(in: 720..<2640) != 3 || history.average(in: 960..<1920) != nil
            || history.average(in: 2880..<4800) != nil {
            problems.append("語音 SNR 沒有依圖框涵蓋的同步取樣數計算")
        }
        if !history.syncedForMajority(of: 719..<2640) || history.syncedForMajority(of: 720..<2640)
            || history.syncedForMajority(of: 721..<2640) || history.syncedForMajority(of: 2880..<4800) {
            problems.append("判斷原速畫面誤鎖時，V2 同步必須超過該幀的一半")
        }
        let labels = AppModel.videoTimeline(for: frames, stampSNR: true).pictures.map { $0.label ?? "（沒有）" }
        let pictureLabels = ["2026-12-31 · SNR 12.3 dB · 261201-2", "2027-01-01 · SNR −4.7 dB · 261201-3", "2027-01-01 · SNR 28.0 dB · 261122-3"]
        let expectedLabels = [pictureLabels[0] + " · RADE V2 SNR −3.6 dB", pictureLabels[1], pictureLabels[2] + " · RADE V2 SNR 0.0 dB"]
        if labels != expectedLabels { problems.append("要印的字是 \(labels.joined(separator: "、"))") }
        if AppModel.videoTimeline(for: frames).pictures.contains(where: { $0.label != nil }) { problems.append("沒有要印的時候時間軸裡卻有字") }

        // 含日期、語音數值的整行也要放得進畫面。
        let cornerWidth = SequenceVideo.width, cornerHeight = 80
        let rects = labels.map { SequenceVideo.stampRect(for: $0) }
        for (index, rect) in rects.enumerated() where rect.minX < 4 || rect.minY < 4 || rect.maxX > CGFloat(cornerWidth - 4) || rect.maxY > CGFloat(cornerHeight)
            || (frames[index].radeV2SnrDb == nil && rect.width * rect.height > 0.06 * CGFloat(SequenceVideo.width * SequenceVideo.height)) {
            let label = labels[index]
            problems.append("「\(label)」那一塊的位置是 \(Int(rect.minX)),\(Int(rect.minY)) 起 \(Int(rect.width))×\(Int(rect.height))")
        }

        let settings = AppSettings(store: nil)
        let model = AppModel(settings: settings, live: false)
        if settings.stampVideoSNR { problems.append("預設就會印訊雜比") }
        /// 照設定存一次影片再讀回來：每一格縮回 96×72 的畫面，以及每一格左上角那一塊原尺寸的畫面
        func export(stamp: Bool) -> (frames: [Data], corners: [Data])? {
            let url = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-stamp-\(getpid())-\(stamp ? 1 : 0).mp4")
            defer { try? FileManager.default.removeItem(at: url) }
            settings.stampVideoSNR = stamp
            var result: Result<SequenceVideo.Summary, Error>?
            model.exportSequence(frames, to: url) { result = $0 }
            guard Demo.wait(timeout: 60, until: { result != nil }), case .success? = result,
                  let video = readVideo(url, corner: (cornerWidth, cornerHeight)), video.frames.count == video.corners.count else { return nil }
            return (video.frames, video.corners)
        }
        guard let stamped = export(stamp: true), let plain = export(stamp: false), stamped.frames.count == plain.frames.count,
              stamped.frames.count >= 2 * 24 + 12 else {
            report(name, false, (problems + ["影片存不出來或讀不回來"]).joined(separator: "；"))
            return
        }
        var details: [String] = []
        for index in 0..<3 {
            let at = 24 * index + 12   // 這一張顯示到一半的那一格
            func expected(_ label: String?) -> Data? {
                cornerRGB(of: SequenceVideo.frameImage(SequenceVideo.Picture(image: images[index], start: 0, label: label)), width: cornerWidth, height: cornerHeight)
            }
            guard let own = expected(labels[index]), let bare = expected(nil) else {
                problems.append("第 \(index + 1) 張預期的樣子算不出來")
                continue
            }
            let rect = rects[index]
            let match = difference(stamped.corners[at], own, width: cornerWidth, in: rect)
            let unstamped = difference(stamped.corners[at], bare, width: cornerWidth, in: rect)
            // 印上別張的訊雜比或別的模型名會是什麼樣子：在能區分兩份字樣的像素上核對實際 MP4
            var confused = 255.0
            var alternatives = labels.enumerated().filter { $0.offset != index }.map(\.element)
            alternatives.append("2027-02-02" + String(labels[index].dropFirst(10)))
            // 同張圖與相同模型，只有語音數字錯誤；第二張則特別驗證沒有沿用前一張的數值。
            alternatives.append(pictureLabels[index] + " · RADE V2 SNR 8.6 dB")
            for alternative in alternatives {
                guard let wrong = expected(alternative) else { continue }
                var delta = 0, count = 0
                for j in 0..<min(own.count, wrong.count, stamped.corners[at].count) {
                    let o = Int(own[j]), w = Int(wrong[j]), s = Int(stamped.corners[at][j])
                    if abs(o - w) < 32 { continue }
                    delta += abs(s - w) - abs(s - o)
                    count += 1
                }
                confused = min(confused, count > 0 ? Double(delta) / Double(count) : 0.0)
            }
            if match > 12 || unstamped < 20 || confused < 20 {
                problems.append(String(format: "第 %d 張左上角不是「%@」（和預期的平均差 %.1f、和沒印字的差 %.1f、印成別張的話多差 %.1f）", index + 1, labels[index],
                                       match, unstamped, confused))
            }
            // 沒勾的那一份：左上角是原來的畫面
            let clean = difference(plain.corners[at], bare, width: cornerWidth, in: rect)
            if clean > 12 { problems.append(String(format: "沒有勾的時候第 %d 張的左上角也被改了（和原來的畫面平均差 %.1f）", index + 1, clean)) }
            // 那一塊以外：和原圖一樣，勾不勾沒有差別（那一塊在 96×72 的畫面裡不超過最上面 8 列）
            let rest = difference(stamped.frames[at], pictures[index], rows: 8..<NBTV.imageHeight)
            let same = difference(stamped.frames[at], plain.frames[at], rows: 8..<NBTV.imageHeight)
            if rest > 8 || same > 3 { problems.append(String(format: "第 %d 張印字以外的地方變了（和原圖平均差 %.1f、和沒勾的差 %.1f）", index + 1, rest, same)) }
            details.append(String(format: "第 %d 張「%@」和預期的平均差 %.1f／255（沒印字的話 %.0f）", index + 1, labels[index], match, unstamped))
        }

        // 存檔對話框裡的核取方塊：照設定顯示；按一下，設定跟著改（下次存影片時沿用）
        settings.stampVideoSNR = true
        let options = VideoSaveOptions(settings: settings)
        if options.stampBox.state != .on { problems.append("設定是要印，核取方塊卻沒有勾") }
        options.stampBox.performClick(nil)
        if settings.stampVideoSNR || options.stampBox.state != .off { problems.append("按了核取方塊，設定沒有跟著改") }
        if VideoSaveOptions(settings: settings).stampBox.state != .off { problems.append("設定是不印，新開的對話框卻勾著") }
        let box = options.stampBox.frame
        if box.width < options.stampBox.fittingSize.width || !options.view.bounds.contains(box) { problems.append("核取方塊的字放不下") }
        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") + "；沒勾的時候左上角是原來的畫面；核取方塊按了會改設定"
                   : problems.joined(separator: "；"))
    }

    // MARK: 影片來源的發射流程

    /// 記錄用的 PTT：把每一次按下、放開記下來，不碰任何硬體。
    private final class RecordingPTT: PTTDriver {
        private let lock = NSLock()
        private var states: [Bool] = []
        /// 放開要花幾秒（像真的 PTT 要等電台回覆那樣）；用來分辨「有等放開做完」和「只是把放開排進佇列」
        var releaseDelay = 0.0
        /// 按下要花幾秒：這段時間裡發射停在「準備中」，用來測還沒開始送就取消
        var pressDelay = 0.0
        func key(_ on: Bool) throws {
            if !on, releaseDelay > 0 { usleep(UInt32(releaseDelay * 1_000_000)) }
            if on, pressDelay > 0 { usleep(UInt32(pressDelay * 1_000_000)) }
            lock.lock()
            states.append(on)
            lock.unlock()
        }
        /// 到目前為止的紀錄，取走之後清空
        func take() -> [Bool] {
            lock.lock()
            defer { lock.unlock() }
            let result = states
            states.removeAll()
            return result
        }
    }

    /// 收下模擬的輸出裝置取走的取樣（在別的佇列上被呼叫）。
    private final class SampleCollector {
        private let lock = NSLock()
        private var samples: [Float] = []
        func append(_ block: [Float]) {
            lock.lock()
            samples += block
            lock.unlock()
        }
        func take() -> [Float] {
            lock.lock()
            defer { lock.unlock() }
            let result = samples
            samples.removeAll()
            return result
        }
    }

    /// 八條直的彩條（96×72）：和內附的三張測試圖都不像，當第四張圖用。
    private static func colorBars() -> Data {
        let colors: [[UInt8]] = [[255, 255, 255], [255, 255, 0], [0, 255, 255], [0, 255, 0], [255, 0, 255], [255, 0, 0], [0, 0, 255], [0, 0, 0]]
        var rgb = Data(capacity: NBTV.rgbBytes)
        for _ in 0..<NBTV.imageHeight {
            for x in 0..<NBTV.imageWidth { rgb.append(contentsOf: colors[x * colors.count / NBTV.imageWidth]) }
        }
        return rgb
    }

    /// 兩張一樣大的畫面平均每個值差多少。
    private static func difference(_ a: Data, _ b: Data) -> Double {
        guard a.count == b.count, !a.isEmpty else { return 255 }
        var total = 0
        for (x, y) in zip(a, b) { total += abs(Int(x) - Int(y)) }
        return Double(total) / Double(a.count)
    }

    /// 用影片檔當來源的整個發射流程。用的是 app 真正的狀態物件（AppModel），只把音訊輸出換成模擬的裝置、
    /// PTT 換成記錄用的，所以不需要任何裝置，也不會真的發出聲音：
    ///   * 不循環的影片開了之後停在開頭；按下發射才開始播
    ///   * 影片播完，再送出它的最後一格，然後自動停止、放開 PTT、回到待機
    ///   * 送出去的每一張都解得回來：第一張是影片開頭的畫面，最後一張是結尾的畫面
    ///   * 影片停在結尾時再按一次發射，會回到開頭重新來過
    ///   * 播到一半按停止，影片當下就跟著暫停；再按一次發射，從停下的地方接著播到結尾
    ///   * 勾了循環播放就不會自動停止，要按停止；按了停止影片一樣跟著暫停
    ///   * 還沒開始送音訊就取消的，影片維持原來的樣子
    private static func testVideoTransmit(_ image: Data) {
        let name = "影片來源：發射時自動播放、停止時暫停、播完自動停止"
        let seconds = 3
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-tx-\(getpid()).mp4")
        defer { try? FileManager.default.removeItem(at: url) }
        guard let cg = NBTV.image(fromRGB: image), Demo.makeVideo(at: url, from: cg, seconds: seconds, fps: 10) else {
            report(name, false, "示範影片做不出來")
            return
        }
        // 另外開一份同樣的影片，用來取指定位置那一格縮成 96×72 的樣子，之後拿來認收到的畫面
        let reference = VideoFileSource()
        defer { reference.close() }
        var referenceOpened: Bool?
        reference.open(url) { referenceOpened = $0 }
        guard Demo.wait(timeout: 10, until: { referenceOpened != nil }), referenceOpened == true else {
            report(name, false, "影片無法開啟")
            return
        }
        func picture(at time: Double) -> Data? {
            // 等位置確實移過去了再取，才不會拿到上一個位置留下來的那一格
            var arrived = false
            reference.player.seek(to: CMTime(seconds: time, preferredTimescale: 600), toleranceBefore: .zero, toleranceAfter: .zero) { _ in
                DispatchQueue.main.async { arrived = true }
            }
            guard Demo.wait(timeout: 5, until: { arrived }) else { return nil }
            var rgb: Data?
            _ = Demo.wait(timeout: 5) {
                if let buffer = reference.copyCurrentFrame() { rgb = FrameScaler.scale(buffer, mode: .fill)?.rgb }
                return rgb != nil
            }
            return rgb
        }
        let first = picture(at: 0), last = picture(at: Double(seconds))
        guard let first, let last, difference(first, last) > 12 else {
            report(name, false, "取不到影片開頭與結尾的畫面，或兩者太像（開頭\(first == nil ? "沒取到" : "有")、結尾\(last == nil ? "沒取到" : "有")"
                   + (first != nil && last != nil ? String(format: "，平均差 %.1f", difference(first!, last!)) : "") + "）")
            return
        }

        setenv("NBTV_NO_DEVICES", "1", 1)   // 狀態物件啟動時不開輸入裝置與鏡頭
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.sourceKind = .video
        settings.loopVideo = false
        settings.txModeID = 12   // 模式 12：每張 1.04 秒
        let ptt = RecordingPTT()
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let sent = SampleCollector()
        model.debugUseSimulatedOutput { sent.append($0) }
        model.start()
        defer { model.shutdown() }

        var opened: Bool?
        model.openVideo(url) { opened = $0 }
        guard Demo.wait(timeout: 10, until: { opened != nil }), opened == true, Demo.wait(timeout: 10, until: { model.canTransmit }) else {
            report(name, false, "影片開不起來，或一直沒有來源畫面")
            return
        }
        Demo.spin(0.6)
        var problems: [String] = []
        if model.videoPlaying || model.videoPosition > 0.2 { problems.append("不循環的影片開了之後沒有停在開頭") }

        /// 按下發射，等它自己結束；回傳（影片有沒有自己開始播、送出幾張、解回來的畫面）。
        func transmitOnce(_ label: String) -> (frames: [DecodedFrame], count: Int)? {
            _ = sent.take()
            _ = ptt.take()
            model.startTransmit()
            var played = false
            let finished = Demo.wait(timeout: 25) {
                if model.txPhase != .idle, model.videoPlaying { played = true }
                return model.txPhase == .idle
            }
            guard finished else {
                problems.append("\(label)：影片播完之後沒有自動停止")
                model.stopTransmit()
                _ = Demo.wait(timeout: 10) { model.txPhase == .idle }
                return nil
            }
            if !played { problems.append("\(label)：按下發射之後影片沒有開始播放") }
            Demo.spin(0.3)   // PTT 的放開在背景佇列上做
            if ptt.take() != [true, false] { problems.append("\(label)：PTT 不是「按下一次、放開一次」") }
            if model.videoPlaying || model.videoPosition < Double(seconds) - 0.3 { problems.append("\(label)：結束時影片不在結尾") }
            if let notice = model.notice { problems.append("\(label)：\(notice)") }
            let frames = Demo.receive(sent.take() + Demo.silence(seconds: 0.5)).flatMap(\.frames)
            return (frames, model.txFramesSent)
        }

        var details: [String] = []
        for label in ["第一次", "影片停在結尾時再按一次"] {
            guard let result = transmitOnce(label) else { continue }
            let good = result.frames.filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }
            // 影片 3 秒、每張 1.04 秒：開頭一張、中間幾張、結尾一張
            if result.count < 4 || result.count > 6 { problems.append("\(label)：送出 \(result.count) 張，預期 4–6 張") }
            if good.count != result.count || result.frames.count != result.count {
                problems.append("\(label)：送出 \(result.count) 張，解回來 \(good.count) 張")
            }
            if let head = good.first?.rgb, let tail = good.last?.rgb {
                if difference(head, first) >= difference(head, last) { problems.append("\(label)：第一張不是影片開頭的畫面") }
                if difference(tail, last) >= difference(tail, first) { problems.append("\(label)：最後一張不是影片結尾的畫面") }
            }
            details.append("\(label)送出 \(result.count) 張、解回 \(good.count) 張")
        }

        // 播到一半按停止：影片當下就跟著暫停，之後不會自己往前走
        var pausedAt: Double?
        _ = sent.take()
        _ = ptt.take()
        model.startTransmit()   // 影片停在結尾，所以這一次從頭來
        // 先等它真的從頭播起來（畫面上的播放位置每 0.1 秒才更新一次，剛開始還留著上一次結尾的數字），再等播到一半
        if Demo.wait(timeout: 10, until: { model.txPhase == .transmitting && model.videoPlaying && model.videoPosition < 1 }),
           Demo.wait(timeout: 10, until: { model.txPhase == .transmitting && model.videoPlaying && model.videoPosition >= 1.4 }) {
            model.stopTransmit()
            let pausedAtOnce = !model.videoPlaying
            let stoppedAt = model.videoPosition
            if !Demo.wait(timeout: 10, until: { model.txPhase == .idle }) { problems.append("播到一半按停止：發射沒有結束") }
            Demo.spin(0.6)   // 影片要是還在播，這段時間會繼續往前走，甚至播完
            if !pausedAtOnce || model.videoPlaying || abs(model.videoPosition - stoppedAt) > 0.15 {
                problems.append(String(format: "播到一半按停止：影片沒有跟著暫停（按停止時在 %.2f 秒，後來在 %.2f 秒%@）", stoppedAt, model.videoPosition,
                                       model.videoPlaying ? "，而且還在播" : ""))
            }
            if stoppedAt > Double(seconds) - 1 { problems.append(String(format: "播到一半按停止：按停止時影片已經到 %.2f 秒，不算一半", stoppedAt)) }
            if ptt.take() != [true, false] { problems.append("播到一半按停止：PTT 不是「按下一次、放開一次」") }
            let frames = Demo.receive(sent.take() + Demo.silence(seconds: 0.5)).flatMap(\.frames)
            let good = frames.filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }
            if good.isEmpty || good.count != model.txFramesSent || frames.count != good.count {
                problems.append("播到一半按停止：送出 \(model.txFramesSent) 張，解回來 \(good.count) 張")
            }
            if let head = good.first?.rgb, difference(head, first) >= difference(head, last) { problems.append("播到一半按停止：第一張不是影片開頭的畫面") }
            details.append(String(format: "播到 %.1f 秒按停止，影片停在 %.1f 秒（送出 %d 張）", stoppedAt, model.videoPosition, model.txFramesSent))
            pausedAt = model.videoPosition
        } else {
            problems.append("播到一半按停止：按下發射之後影片一直沒有播到一半")
            model.stopTransmit()
            _ = Demo.wait(timeout: 10) { model.txPhase == .idle }
        }

        // 再按一次發射：從停下的地方接著播（第一張是停下的那一格，不是影片開頭），播完照樣自動停止
        if let pausedAt {
            let label = "停下之後再按一次"
            if let here = picture(at: pausedAt), min(difference(here, first), difference(here, last)) > 4 {
                if let result = transmitOnce(label) {
                    let good = result.frames.filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }
                    // 剩下一秒半左右：停下的那一格、中間一張、結尾一張
                    if result.count < 2 || result.count > 4 { problems.append("\(label)：送出 \(result.count) 張，預期 2–4 張") }
                    if good.count != result.count || result.frames.count != result.count {
                        problems.append("\(label)：送出 \(result.count) 張，解回來 \(good.count) 張")
                    }
                    if let head = good.first?.rgb, let tail = good.last?.rgb {
                        if difference(head, here) >= difference(head, first) { problems.append("\(label)：沒有從停下的地方接著播（第一張是影片開頭的畫面）") }
                        if difference(tail, last) >= difference(tail, first) { problems.append("\(label)：最後一張不是影片結尾的畫面") }
                    }
                    details.append("\(label)從停下的地方接著送出 \(result.count) 張")
                }
            } else {
                problems.append("\(label)：取不到影片停下那個位置的畫面，或它和開頭、結尾太像")
            }
        }

        // 循環播放：影片播完會從頭再播，發射不會自己停；按了停止，影片一樣跟著暫停
        settings.loopVideo = true
        _ = sent.take()
        _ = ptt.take()
        model.startTransmit()
        let stoppedByItself = Demo.wait(timeout: Double(seconds) + 3.5) { model.txPhase == .idle }
        if stoppedByItself {
            problems.append("循環播放時發射自己停了")
        } else {
            model.stopTransmit()
            let pausedAtOnce = !model.videoPlaying
            if !Demo.wait(timeout: 10, until: { model.txPhase == .idle }) { problems.append("循環播放時按停止沒有結束發射") }
            Demo.spin(0.3)
            // 按停止的時候影片可能剛好在從結尾跳回開頭，所以不比按下那一刻的位置，只看停下來之後還有沒有在動
            let rested = model.videoPosition
            Demo.spin(0.5)
            if !pausedAtOnce || model.videoPlaying || abs(model.videoPosition - rested) > 0.05 {
                problems.append(String(format: "循環播放：按停止之後影片沒有跟著暫停（%.2f 秒 → %.2f 秒）", rested, model.videoPosition))
            }
            if ptt.take() != [true, false] { problems.append("循環播放：PTT 不是「按下一次、放開一次」") }
            details.append("循環播放時送了 \(model.txFramesSent) 張、按停止才結束，影片跟著暫停")
        }

        // 還沒開始送音訊就取消（按下發射馬上又按停止）：影片維持原來的樣子。這裡先自己按播放，取消之後它應該還在播
        if !model.videoPlaying { model.toggleVideoPlayback() }
        Demo.spin(0.3)
        _ = ptt.take()
        model.startTransmit()
        model.stopTransmit()
        if model.txPhase != .idle { problems.append("還沒開始送就取消：沒有馬上回到待機") }
        Demo.spin(0.5)
        if !model.videoPlaying { problems.append("還沒開始送就取消：原本在播的影片被暫停了") }
        if ptt.take().last == true { problems.append("還沒開始送就取消：PTT 還按著") }
        _ = Demo.wait(timeout: 10) { model.txPhase == .idle }
        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
        testPauseAtLoopPoint(url)
    }

    /// 循環播放的影片剛好播到結尾的那一瞬間被暫停（例如這時按下停止發射）：「播完了」的通知是排到主執行緒上、
    /// 晚一點才送到的，送到的時候不能又把影片從頭播起來。這裡佔住主執行緒等影片走到結尾，讓通知確實排在暫停的後面。
    private static func testPauseAtLoopPoint(_ url: URL) {
        let name = "循環播放的影片剛好在結尾被暫停"
        let source = VideoFileSource()
        defer { source.close() }
        source.loop = true
        var opened: Bool?
        source.open(url) { opened = $0 }
        guard Demo.wait(timeout: 10, until: { opened != nil }), opened == true, source.duration > 1 else {
            report(name, false, "影片無法開啟")
            return
        }
        source.seek(to: source.duration - 0.6)
        Demo.spin(0.3)
        source.play()
        // 不讓主執行緒的事件迴圈跑：位置不再往前走、而且已經在結尾附近，就是播完了
        var position = source.position, still = 0
        let deadline = Date().addingTimeInterval(5)
        while Date() < deadline, still < 15 {
            usleep(10_000)
            let now = source.position
            still = (now == position && now >= source.duration - 0.2) ? still + 1 : 0
            position = now
        }
        let reached = still >= 15
        source.pause()
        Demo.spin(0.8)   // 通知這時才送到
        let stayed = !source.isPlaying && source.position >= source.duration - 0.2
        let rested = source.position
        // 之後再播放，要從頭來
        source.play()
        let restarted = Demo.wait(timeout: 3) { source.isPlaying && source.position > 0.1 && source.position < source.duration - 1 }
        source.pause()
        report(name, reached && stayed && restarted,
               String(format: "%@；暫停之後停在 %.2f 秒%@；再播放%@從頭來", reached ? "播到了結尾" : "一直沒有播到結尾", rested,
                      stayed ? "" : "（沒有停住）", restarted ? "" : "沒有"))
    }

    // MARK: 圖片序列

    /// 把一段文字寫成檔案（做「不是圖片」「壞掉的圖片」用）。
    private static func writeText(_ text: String, to url: URL) {
        try? Data(text.utf8).write(to: url)
    }

    /// 圖片序列的檔案：選到的資料夾換成它裡面的圖片、照檔名排（數字照大小、不分大小寫）、不是圖片的與隱藏的略過、
    /// 不往子資料夾裡找、同一個檔案只算一次；讀圖時照相片記載的方向轉正，大圖縮到夠用的大小，壞掉的檔案讀不進來。
    private static func testImageFiles(_ picture: Data) {
        let name = "圖片序列：挑出圖片檔、照檔名排、照記載的方向轉正"
        let folder = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-images-\(getpid())", isDirectory: true)
        let inner = folder.appendingPathComponent("sub", isDirectory: true)
        try? FileManager.default.removeItem(at: folder)
        defer { try? FileManager.default.removeItem(at: folder) }
        guard (try? FileManager.default.createDirectory(at: inner, withIntermediateDirectories: true)) != nil,
              let image = NBTV.image(fromRGB: picture) else {
            report(name, false, "暫存資料夾建不起來")
            return
        }
        var problems: [String] = []
        for file in ["10.png", "2.png", "1.png", "b.JPG", "A.jpg", ".hidden.png", "sub/inner.png"] {
            if !Demo.writeImage(image, to: folder.appendingPathComponent(file)) { problems.append("寫不出 \(file)") }
        }
        writeText("不是圖片", to: folder.appendingPathComponent("notes.txt"))
        writeText("<svg xmlns=\"http://www.w3.org/2000/svg\"/>", to: folder.appendingPathComponent("vector.svg"))
        writeText("不是影片", to: folder.appendingPathComponent("clip.mp4"))

        func names(_ selection: [URL]) -> [String] { ImageSequenceSource.files(from: selection).map(\.lastPathComponent) }
        let expected = ["1.png", "2.png", "10.png", "A.jpg", "b.JPG"]
        let whole = names([folder])
        if whole != expected { problems.append("選資料夾：得到 \(whole.joined(separator: "、"))，預期 \(expected.joined(separator: "、"))") }
        // 一個一個點檔案、順序亂的、同一個檔案又隨資料夾再選到一次、夾著不是圖片的：結果一樣
        let mixed = names([folder.appendingPathComponent("10.png"), folder.appendingPathComponent("notes.txt"), folder,
                           folder.appendingPathComponent("2.png"), folder.appendingPathComponent("不存在.png")])
        if mixed != expected { problems.append("混著選：得到 \(mixed.joined(separator: "、"))") }
        let picked = names([folder.appendingPathComponent("b.JPG"), folder.appendingPathComponent("10.png"), folder.appendingPathComponent("2.png")])
        if picked != ["2.png", "10.png", "b.JPG"] { problems.append("只選三個檔案：得到 \(picked.joined(separator: "、"))") }
        if names([inner]) != ["inner.png"] { problems.append("選子資料夾：得到 \(names([inner]).joined(separator: "、"))") }
        if !names([folder.appendingPathComponent("notes.txt"), folder.appendingPathComponent("vector.svg")]).isEmpty {
            problems.append("不是圖片（或讀不進來的類型）的檔案被當成圖片")
        }

        // 記載的方向：存進去的像素不動，另外記「看的時候要轉幾度」。讀進來的要和自己把像素轉好的一樣
        var details = ["資料夾裡 \(whole.count) 張：\(whole.joined(separator: "、"))"]
        let turned: [(file: String, orientation: Int, turns: Int)] = [("turn6.jpg", 6, 1), ("turn3.tiff", 3, 2), ("turn8.jpg", 8, 3), ("turn6.heic", 6, 1)]
        for item in turned {
            let url = folder.appendingPathComponent("sub/" + item.file)
            guard Demo.writeImage(image, to: url, scale: 10, orientation: item.orientation) else {
                // 這台電腦寫不出 HEIC（沒有那種編碼器）就不測它；其他的一定要寫得出來
                if item.file.hasSuffix(".heic") { details.append("\(item.file)：這台電腦寫不出來，略過") } else { problems.append("寫不出 \(item.file)") }
                continue
            }
            guard let loaded = ImageSequenceSource.load(url), let actual = FrameScaler.scale(loaded.image, mode: .fit),
                  let upright = FrameScaler.scale(image, mode: .fit, quarterTurns: item.turns), let ignored = FrameScaler.scale(image, mode: .fit) else {
                // HEIC 要靠這台電腦的 HEVC 解碼器（虛擬機不一定有）：讀不進來就不測它；JPEG、TIFF 一定要讀得進來
                if item.file.hasSuffix(".heic") { details.append("\(item.file)：這台電腦讀不進來，略過") } else { problems.append("\(item.file) 讀不進來") }
                continue
            }
            let sideways = item.turns % 2 != 0
            let size = CGSize(width: (sideways ? image.height : image.width) * 10, height: (sideways ? image.width : image.height) * 10)
            let mean = difference(actual, upright), wrong = item.turns == 2 ? difference(actual, ignored) : 255
            // 轉 180 度的寬高不變，「沒有照方向轉」要靠內容看：和沒轉的那一張要差很多
            if loaded.size != size || mean > 6 || wrong < 20 {
                problems.append(String(format: "%@：大小 %d×%d（預期 %d×%d），和轉正的平均差 %.1f／255", item.file, Int(loaded.size.width), Int(loaded.size.height),
                                       Int(size.width), Int(size.height), mean))
            }
            // 960×720 的圖不整張解開：短邊留 384 像素（輸出的四倍）就夠
            if min(loaded.image.width, loaded.image.height) != 384 {
                problems.append("\(item.file)：讀進來是 \(loaded.image.width)×\(loaded.image.height)，短邊預期 384")
            }
            details.append(String(format: "%@（方向 %d）%d×%d、平均差 %.1f", item.file, item.orientation, Int(loaded.size.width), Int(loaded.size.height), mean))
        }
        // 小圖不放大；壞掉的檔案（副檔名是圖片、內容不是）讀不進來
        if let small = ImageSequenceSource.load(folder.appendingPathComponent("1.png")) {
            if small.image.width != image.width || small.image.height != image.height || small.size != CGSize(width: image.width, height: image.height) {
                problems.append("96×72 的小圖讀進來變成 \(small.image.width)×\(small.image.height)")
            }
            if let rgb = FrameScaler.scale(small.image, mode: .fill), difference(rgb, picture) > 0.5 {
                problems.append(String(format: "96×72 的圖讀進來再縮成 96×72，和原圖平均差 %.2f", difference(rgb, picture)))
            }
        } else {
            problems.append("1.png 讀不進來")
        }
        let broken = folder.appendingPathComponent("broken.png")
        writeText("這不是 PNG", to: broken)
        if !ImageSequenceSource.isImage(broken) || ImageSequenceSource.load(broken) != nil { problems.append("壞掉的圖片檔沒有被認出來") }
        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
    }

    /// 圖片序列與「存成影片時印上訊雜比」配上畫面是 192×144 的模式（用模式 5）：這兩樣是照 96×72 寫的，
    /// 這裡確認它們跟著模式的畫面大小。
    ///   * 預覽：模式 12 時是那張圖縮成 96×72 的樣子；換成模式 5，重算成 192×144
    ///   * 發射：兩張依序各送一次、自動停止；解回來是模式 5、192×144，各自就是那一張圖縮成 192×144 的樣子
    ///   * 存影片：192×144 的畫面一樣是 960×720 的一格（每個像素放大五倍），字印在同一個位置，那一塊以外不受影響
    private static func testLargeImageSequence(_ pictures: [Data]) {
        let name = "圖片序列與存影片印訊雜比：配上 192×144 的模式"
        guard let mode = Modes.find(5), mode.largePicture else {
            report(name, false, "app 裡沒有模式 5（少了它的權重檔）")
            return
        }
        let large = mode.pictureSize
        let folder = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-sequence-fm-\(getpid())", isDirectory: true)
        try? FileManager.default.removeItem(at: folder)
        defer { try? FileManager.default.removeItem(at: folder) }
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        let fileNames = ["pic1.png", "pic2.png"]
        var references: [Data] = []   // 各張圖縮成 192×144 的樣子
        var small: [Data] = []        // 縮成 96×72 的樣子
        for (index, rgb) in pictures.prefix(2).enumerated() {
            let url = folder.appendingPathComponent(fileNames[index])
            guard let image = NBTV.image(fromRGB: rgb), Demo.writeImage(image, to: url, scale: 4), let loaded = ImageSequenceSource.load(url),
                  let big = FrameScaler.scale(loaded.image, mode: .fill, size: large), let little = FrameScaler.scale(loaded.image, mode: .fill) else { break }
            references.append(big)
            small.append(little)
        }
        guard references.count == 2, references[0].count == large.rgbBytes, small[0].count == NBTV.rgbBytes else {
            report(name, false, "測試用的圖片檔做不出來")
            return
        }

        setenv("NBTV_NO_DEVICES", "1", 1)   // 狀態物件啟動時不開輸入裝置與鏡頭
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.sourceKind = .images
        settings.txModeID = 12   // 先用畫面是 96×72 的模式
        let ptt = RecordingPTT()
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let sent = SampleCollector()
        model.debugUseSimulatedOutput { sent.append($0) }
        model.start()
        defer { model.shutdown() }

        var problems: [String] = []
        var details: [String] = []
        if model.openImages([folder]) != 2 { problems.append("選資料夾之後有 \(model.imageFiles.count) 張") }
        if !Demo.wait(timeout: 10, until: { bytes(of: model.sourcePreview).map { $0.count == NBTV.rgbBytes && difference($0, small[0]) < 0.5 } == true }) {
            problems.append("模式 12：預覽不是第一張縮成 96×72 的樣子")
        }
        // 換成畫面是 192×144 的模式：預覽重算成那個大小
        settings.txModeID = mode.id
        if !Demo.wait(timeout: 10, until: { bytes(of: model.sourcePreview).map { $0.count == large.rgbBytes && difference($0, references[0]) < 0.5 } == true }) {
            problems.append("換成模式 \(mode.id) 之後，預覽沒有變成第一張縮成 \(large.text) 的樣子")
        }
        if model.txPictureSize != large { problems.append("送出的大小是 \(model.txPictureSize.text)") }

        // 兩張依序各送一次，送完自己停
        _ = sent.take()
        _ = ptt.take()
        model.startTransmit()
        if !Demo.wait(timeout: 40, until: { model.txPhase == .idle && model.txFramesSent >= 1 }) {
            problems.append("發射沒有結束" + (model.notice.map { "（\($0)）" } ?? ""))
            model.abortTransmit()
            _ = Demo.wait(timeout: 10) { model.txPhase == .idle }
        }
        Demo.spin(0.3)   // PTT 的放開在背景佇列上做
        if ptt.take() != [true, false] { problems.append("PTT 不是「按下一次、放開一次」") }
        if let notice = model.notice { problems.append(notice) }
        let frames = Demo.receive(sent.take() + Demo.silence(seconds: 0.5)).flatMap(\.frames)
        let good = frames.filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" && $0.modeID == mode.id && $0.rgb?.count == large.rgbBytes }
        if good.count != 2 || frames.count != 2 || model.txFramesSent != 2 {
            problems.append("送出 \(model.txFramesSent) 張，收到 \(frames.count) 張，其中是模式 \(mode.id)、\(large.text) 而且解得出來的有 \(good.count) 張，預期都是 2")
        } else {
            var worst = 0.0
            for (index, frame) in good.enumerated() {
                guard let rgb = frame.rgb else { continue }
                let own = difference(rgb, references[index]), other = difference(rgb, references[1 - index])
                worst = max(worst, own)
                // 編碼有損失，和原圖不會完全一樣；但要比另一張像得多
                if own > 12 || other < 2 * own { problems.append(String(format: "第 %d 張解回來和自己那張圖平均差 %.1f、和另一張差 %.1f", index + 1, own, other)) }
            }
            details.append(String(format: "兩張依序送出、自動停止，解回來是模式 %d、%@，和原圖平均最多差 %.1f／255", mode.id, large.text, worst))
        }
        if model.imageIndex != 0 { problems.append("送完之後位置沒有回到第一張（在第 \(model.imageIndex + 1) 張）") }

        // 存成影片時印上訊雜比：192×144 的畫面
        let label = "SNR 12.3 dB"
        let rect = SequenceVideo.stampRect(for: label)
        let cornerWidth = 400, cornerHeight = 100
        if let picture = NBTV.image(fromRGB: references[0]),
           let stamped = SequenceVideo.frameImage(SequenceVideo.Picture(image: picture, start: 0, label: label)),
           let bare = SequenceVideo.frameImage(SequenceVideo.Picture(image: picture, start: 0)),
           let stampedCorner = cornerRGB(of: stamped, width: cornerWidth, height: cornerHeight),
           let bareCorner = cornerRGB(of: bare, width: cornerWidth, height: cornerHeight) {
            if stamped.width != SequenceVideo.width || stamped.height != SequenceVideo.height { problems.append("影片的一格是 \(stamped.width)×\(stamped.height)") }
            // 沒印字的那一格：畫面的每個像素放大五倍
            let times = SequenceVideo.width / large.width
            var expected = Data(capacity: cornerWidth * cornerHeight * 3)
            for y in 0..<cornerHeight {
                for x in 0..<cornerWidth {
                    let offset = 3 * ((y / times) * large.width + x / times)
                    expected.append(contentsOf: references[0][offset..<(offset + 3)])
                }
            }
            let enlarged = difference(bareCorner, expected)
            let inside = difference(stampedCorner, bareCorner, width: cornerWidth, in: rect)
            let below = difference(stampedCorner, bareCorner, width: cornerWidth,
                                   in: CGRect(x: 0, y: rect.maxY + 2, width: CGFloat(cornerWidth), height: CGFloat(cornerHeight) - rect.maxY - 2))
            if times != 5 || enlarged > 1 || inside < 20 || below != 0 {
                problems.append(String(format: "存影片：放大 %d 倍，沒印字的那一格和放大的畫面平均差 %.2f，印字的那一塊差 %.1f，那一塊下面差 %.2f", times, enlarged, inside, below))
            }
            details.append(String(format: "存影片的一格 %d×%d，畫面放大 %d 倍，印字的那一塊和沒印的平均差 %.0f／255", stamped.width, stamped.height, times, inside))
        } else {
            problems.append("192×144 的畫面做不出影片的一格")
        }
        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
    }

    /// 用圖片序列當來源的整個發射流程。和影片來源的測試一樣用 app 真正的狀態物件，音訊輸出換成模擬的、PTT 換成記錄用的：
    ///   * 選了資料夾，預覽是第一張；按下發射，照檔名的順序一張一張送，每張送一次，送完自動停止、放開 PTT，位置回到第一張
    ///   * 送到一半按停止：這一張送完就停；已經取走、還沒送出去的那一張退回去，再按發射從它接著送到最後一張（沒有哪一張被跳過或重複）
    ///   * 立刻停止（最後一張被切掉）：被切掉的那一張下一次重送
    ///   * 還沒開始送就取消：第一張沒有被跳過
    ///   * 勾了循環播放：送完最後一張再從第一張來，不會自己停
    ///   * 只有一張：送一張就停
    ///   * 讀不到的檔案從序列裡拿掉、在底列說明，其餘的照送
    ///   * 上次選的那一批（設定裡記的路徑）啟動時自動帶回來，不見了的檔案略過
    private static func testContactTags(_ image: Data) {
        let name = "通聯標記：空中切換、重複傳送與停發清除"
        let qsy = ContactTag.qsy(kHz: "7128.005")
        guard qsy == .qsy(7_128_005), qsy?.text == "QSY 7128.005 kHz",
              ContactTag.qsy(kHz: "7,1") == .qsy(7100),
              ContactTag.qsy(kHz: "18446744073709551.615") == .qsy(UInt64.max),
              ["", "0", "-1", ".01", "1.1234", "1e3", "18446744073709551.616"].allSatisfy({ ContactTag.qsy(kHz: $0) == nil }) else {
            report(name, false, "QSY 的頻率驗證或顯示有誤")
            return
        }
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-tag-\(getpid()).png")
        defer { try? FileManager.default.removeItem(at: url) }
        guard let cg = NBTV.image(fromRGB: image), Demo.writeImage(cg, to: url, scale: 1) else {
            report(name, false, "無法建立測試圖片")
            return
        }

        setenv("NBTV_NO_DEVICES", "1", 1)
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.sourceKind = .images
        settings.loopImages = true
        settings.txModeID = 14
        let ptt = RecordingPTT()
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let sent = SampleCollector()
        model.debugUseSimulatedOutput { sent.append($0) }
        model.start()
        defer { model.shutdown() }
        guard model.openImages([url]) == 1, Demo.wait(timeout: 8, until: { model.canTransmit }) else {
            report(name, false, "測試圖片未就緒")
            return
        }
        func decode() -> [ContactTag?] {
            let frames = Demo.receive(sent.take() + Demo.silence(seconds: 0.5)).flatMap(\.frames)
            for frame in frames { model.add(frame, time: Date()) }
            return frames.filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }.map(\.contactTag)
        }
        model.toggleContactTag(.cq)
        model.toggleContactTag(.cq)
        guard model.txContactTag == nil else {
            report(name, false, "再次點選 CQ 應取消標記")
            return
        }
        model.toggleContactTag(.seventyThree)
        model.toggleContactTag(.seventyThree)
        guard model.txContactTag == nil else {
            report(name, false, "再次點選 73 應取消標記")
            return
        }
        model.toggleContactTag(.cq)
        model.startTransmit()
        guard Demo.wait(timeout: 12, until: { model.txFrameNumber >= 2 }) else {
            report(name, false, "發射沒有開始")
            return
        }
        model.toggleContactTag(.qsy(7_128_005))
        guard Demo.wait(timeout: 8, until: { model.txFrameNumber >= 5 }) else {
            report(name, false, "發射沒有繼續")
            return
        }
        model.toggleContactTag(.qsy(7_128_005))
        guard Demo.wait(timeout: 8, until: { model.txFrameNumber >= 8 }) else {
            report(name, false, "取消 QSY 後沒有繼續發射")
            return
        }
        model.toggleContactTag(.seventyThree)
        guard Demo.wait(timeout: 8, until: { model.txFrameNumber >= 11 }) else {
            report(name, false, "發射沒有繼續到 73")
            return
        }
        model.stopTransmit()
        guard Demo.wait(timeout: 8, until: { model.txPhase == .idle }) else {
            report(name, false, "停止沒有完成")
            return
        }
        let tags = decode()
        let expected: [ContactTag?] = [.cq, qsy, nil, .seventyThree]
        var runs = [ContactTag?]()
        for tag in tags where runs.isEmpty || runs.last! != tag { runs.append(tag) }
        let historyOK = model.history.prefix(tags.count).map(\.contactTag) == Array(tags.reversed())
        let repeated = expected.allSatisfy { value in tags.filter { $0 == value }.count >= 2 }
        let cleared = model.txContactTag == nil
        settings.loopImages = false
        model.startTransmit()
        guard Demo.wait(timeout: 10, until: { model.txPhase == .idle }) else {
            report(name, false, "第二次發射沒有結束")
            return
        }
        let next = decode()
        report(name, runs == expected && repeated && historyOK && cleared && next == [nil],
               "第一段 " + tags.map { $0?.text ?? "∅" }.joined(separator: " / ")
               + "；第二段 " + next.map { $0?.text ?? "∅" }.joined(separator: " / "))
    }

    private static func testImageTransmit(_ pictures: [Data]) {
        let name = "圖片序列：依序一張一張送、送完自動停止、沒送出去的下次再送"
        let folder = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-sequence-\(getpid())", isDirectory: true)
        try? FileManager.default.removeItem(at: folder)
        defer { try? FileManager.default.removeItem(at: folder) }
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        // 檔名故意讓「照字元排」和「數字照大小排」的結果不同：正確的順序是 2、3、10、11
        let fileNames = ["pic2.png", "pic3.png", "pic10.png", "pic11.png"]
        var references: [Data] = []
        for (index, rgb) in pictures.prefix(4).enumerated() {
            let url = folder.appendingPathComponent(fileNames[index])
            guard let image = NBTV.image(fromRGB: rgb), Demo.writeImage(image, to: url, scale: 4),
                  let loaded = ImageSequenceSource.load(url), let reference = FrameScaler.scale(loaded.image, mode: .fill) else { break }
            references.append(reference)
        }
        guard references.count == 4 else {
            report(name, false, "測試用的圖片檔做不出來")
            return
        }
        /// 一張收到的畫面最像哪一張圖片（0 起算）
        func nearest(_ rgb: Data) -> Int {
            references.indices.min { difference(rgb, references[$0]) < difference(rgb, references[$1]) } ?? -1
        }

        setenv("NBTV_NO_DEVICES", "1", 1)   // 狀態物件啟動時不開輸入裝置與鏡頭
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.sourceKind = .images
        settings.txModeID = 12   // 模式 12：每張 1.04 秒
        let ptt = RecordingPTT()
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let sent = SampleCollector()
        model.debugUseSimulatedOutput { sent.append($0) }
        var traces: [String] = []
        let previousTrace = AppModel.trace
        AppModel.trace = { traces.append($0) }
        defer { AppModel.trace = previousTrace }
        model.start()
        defer { model.shutdown() }

        var problems: [String] = []
        var details: [String] = []
        if model.sourceMessage == nil, model.canTransmit { problems.append("還沒選圖片就可以發射") }
        if model.openImages([folder]) != 4 || model.imageFiles.map(\.lastPathComponent) != fileNames {
            problems.append("選資料夾之後的順序是 \(model.imageFiles.map(\.lastPathComponent).joined(separator: "、"))")
        }
        guard Demo.wait(timeout: 10, until: { model.canTransmit && model.sourcePreview != nil }) else {
            report(name, false, "選了圖片之後一直沒有來源畫面")
            return
        }
        if model.imageIndex != 0 || bytes(of: model.sourcePreview).map({ difference($0, references[0]) > 0.5 }) != false
            || model.sourceSize != CGSize(width: 384, height: 288) {
            problems.append("選了圖片之後，預覽不是第一張")
        }
        // 位置移到第三張：預覽跟著換（預覽是「下一張要送的」）
        model.selectImage(2)
        if !Demo.wait(timeout: 5, until: { bytes(of: model.sourcePreview).map { difference($0, references[2]) < 0.5 } == true }) {
            problems.append("位置移到第三張，預覽沒有跟著換")
        }
        if Voice.available {
            model.setVoiceOnly(true)
            model.setVoiceOnly(false)
            if model.imageIndex != 2 || model.nextImage?.lastPathComponent != fileNames[2] || model.requestedTransmitVoiceLayout != nil {
                problems.append("從純語音切回影像後，圖片序列位置或語音開關改變了")
            }
        }
        model.selectImage(99)
        if model.imageIndex != 3 { problems.append("位置超出範圍時沒有停在最後一張") }
        model.selectImage(0)

        /// 等這一次發射結束，回傳解回來的每一張各是第幾張圖片；label 用在出問題時的說明。
        /// expectNotice：這一次底列本來就該有訊息；cutShort：最後一張是被切掉的，收到解不出來的殘幀不算問題。
        func finish(_ label: String, expectNotice: Bool = false, cutShort: Bool = false, checkContinuity: Bool = false) -> [Int] {
            if !Demo.wait(timeout: 25, until: { model.txPhase == .idle }) {
                problems.append("\(label)：發射沒有結束")
                model.abortTransmit()
                _ = Demo.wait(timeout: 10) { model.txPhase == .idle }
            }
            Demo.spin(0.3)   // PTT 的放開在背景佇列上做
            let keyed = ptt.take()
            if !keyed.isEmpty, keyed != [true, false] { problems.append("\(label)：PTT 不是「按下一次、放開一次」") }
            if !expectNotice, let notice = model.notice { problems.append("\(label)：\(notice)") }
            let audio = sent.take()
            if checkContinuity {
                if keyed != [true, false] { problems.append("連續送圖應共用一次 PTT") }
                // 掃描兩個非靜音取樣之間的最長空檔，排除 PTT 開頭和收尾的靜音。
                var previous: Int?, gap = 0
                for i in audio.indices where abs(audio[i]) > 1e-6 {
                    if let previous { gap = max(gap, i - previous - 1) }
                    previous = i
                }
                if previous == nil || gap >= NBTV.sampleRate / 1000 { problems.append("換圖時的發射音訊出現靜音：\(gap) 個取樣") }
                details.append("\(label)：圖與圖之間最長連續靜音 \(gap) 個取樣（48 kHz）")
            }
            let frames = Demo.receive(audio + Demo.silence(seconds: 0.5)).flatMap(\.frames)
            let good = frames.filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }
            if checkContinuity, !zip(good, good.dropFirst()).allSatisfy({ $1.sequence == (($0.sequence + 1) & 255) }) {
                problems.append("\(label)：空中幀序號不連續")
            }
            if good.count != frames.count, !cutShort { problems.append("\(label)：收到 \(frames.count) 張，其中解得出來的只有 \(good.count) 張") }
            return good.compactMap { $0.rgb.map(nearest) }
        }
        func begin() {
            _ = sent.take()
            _ = ptt.take()
            traces.removeAll()
            model.startTransmit()
        }
        func text(_ order: [Int]) -> String { order.isEmpty ? "沒有" : order.map { String($0 + 1) }.joined(separator: "、") }

        // 1. 從頭送到尾：四張各一次，送完自己停，位置回到第一張
        settings.txModeID = 11   // 每張 2.72 秒；主執行緒停頓的這段時間會跨過第一張的結尾。
        begin()
        if !Demo.wait(timeout: 10, until: { model.txFrameProgress > 1.3 }) { problems.append("圖片序列沒有開始播放第一張") }
        Thread.sleep(forTimeInterval: 1.65)
        var order = finish("從頭送到尾", checkContinuity: true)
        if order != [0, 1, 2, 3] || model.txFramesSent != 4 {
            problems.append("從頭送到尾：送出 \(model.txFramesSent) 張，解回來的是第 \(text(order)) 張，預期 1、2、3、4")
        }
        if model.imageIndex != 0 { problems.append("送完之後位置沒有回到第一張（在第 \(model.imageIndex + 1) 張）") }
        details.append("四張照檔名的順序各送一次、自動停止")

        // 第二張已在佇列，還有充足時間時換成第四張，空中序號和波形仍然要接續。
        begin()
        if !Demo.wait(timeout: 10, until: { model.txFrameProgress > 0.7 && model.imageIndex == 2 }) { problems.append("第二張未預排") }
        model.selectImage(3)
        if finish("預排後改位置", checkContinuity: true) != [0, 3] { problems.append("手動選的第四張沒有緊接第一張") }

        // 在邊界前剩不到 0.3 秒換一批：保留將要播的第二張，第三個位置接上新序列。
        begin()
        if !Demo.wait(timeout: 10, until: { model.txFrameProgress > 2.42 }) { problems.append("沒有播到快換圖的位置") }
        _ = model.openImages([folder.appendingPathComponent(fileNames[3])])
        if finish("臨近邊界換一批", checkContinuity: true) != [0, 1, 3] { problems.append("換一批時已排好的一張與新序列未接續") }
        _ = model.openImages([folder])
        settings.txModeID = 12

        // 預先準備最後一張之後，正在播的倒數第二張仍然可以正常按停止。
        model.selectImage(2)
        begin()
        if !Demo.wait(timeout: 10, until: { model.txFrameProgress > 0.5 && model.imageIndex == 0 }) {
            problems.append("播放倒數第二張時尚未預取最後一張")
        }
        model.stopTransmit()
        if finish("最後一張還沒輪到就按停止") != [2] || model.imageIndex != 3 { problems.append("尚未開始播放的最後一張應留待下次發射") }
        model.selectImage(0)

        // 2. 第二張送到後半才按停止：第三張這時已經取走（編好排進佇列，或還在編），不會送出去，要退回去
        begin()
        if Demo.wait(timeout: 15, until: { model.txPhase == .transmitting && model.imageIndex == 3 }) {
            Demo.spin(0.25)
            model.stopTransmit()
            let rolledBack = model.imageIndex
            order = finish("送到一半按停止")
            let how = traces.contains { $0.contains("已經排進佇列但還沒開始播") } ? "已經排進佇列" : (traces.contains { $0.contains("剛編好：不送") } ? "還在編碼" : "不明")
            if order != [0, 1] { problems.append("送到一半按停止：解回來的是第 \(text(order)) 張，預期 1、2") }
            if rolledBack != 2 || model.imageIndex != 2 {
                problems.append("送到一半按停止：取走卻沒送出去的第三張沒有退回去（按停止之後位置在第 \(rolledBack + 1) 張，結束時在第 \(model.imageIndex + 1) 張）")
            }
            // 預覽也跟著回到第三張
            if !Demo.wait(timeout: 5, until: { bytes(of: model.sourcePreview).map { difference($0, references[2]) < 0.5 } == true }) {
                problems.append("送到一半按停止：預覽沒有回到下一張要送的那一張")
            }
            // 再按一次：從第三張接著送到最後一張
            begin()
            order = finish("停下之後再按一次")
            if order != [2, 3] || model.imageIndex != 0 { problems.append("停下之後再按一次：解回來的是第 \(text(order)) 張，預期 3、4") }
            details.append("第二張送到後半按停止（第三張\(how)）→ 只送出 1、2，再按一次接著送 3、4")
        } else {
            problems.append("送到一半按停止：一直沒有送到第二張")
            model.abortTransmit()
            _ = finish("送到一半按停止")
        }

        // 3. 第二張才剛取走就按停止（多半還在編碼）：第一張送完就停，第二張退回去
        model.selectImage(0)
        begin()
        if Demo.wait(timeout: 15, until: { model.txPhase == .transmitting && model.imageIndex == 2 }) {
            model.stopTransmit()
            let rolledBack = model.imageIndex
            order = finish("剛取走下一張就按停止")
            let how = traces.contains { $0.contains("已經排進佇列但還沒開始播") } ? "已經排進佇列" : (traces.contains { $0.contains("剛編好：不送") } ? "還在編碼" : "不明")
            if order != [0] || rolledBack != 1 || model.imageIndex != 1 {
                problems.append("剛取走下一張就按停止：解回來的是第 \(text(order)) 張（預期 1），位置在第 \(model.imageIndex + 1) 張（預期 2）")
            }
            details.append("剛取走第二張就按停止（第二張\(how)）→ 只送出 1，位置回到 2")
        } else {
            problems.append("剛取走下一張就按停止：一直沒有取到第二張")
            model.abortTransmit()
            _ = finish("剛取走下一張就按停止")
        }

        // 4. 立刻停止：正在送的第二張被切掉，對方解不出來；下一次從它重送
        model.selectImage(0)
        begin()
        if Demo.wait(timeout: 15, until: { model.txPhase == .transmitting && model.txFrameNumber == 2 }) {
            model.abortTransmit()
            let rolledBack = model.imageIndex
            order = finish("立刻停止", expectNotice: true, cutShort: true)
            if order != [0] || rolledBack != 1 { problems.append("立刻停止：解回來的是第 \(text(order)) 張（預期 1），位置在第 \(rolledBack + 1) 張（預期 2）") }
            details.append("第二張送到一半立刻停止 → 位置回到 2")
        } else {
            problems.append("立刻停止：一直沒有送到第二張")
            model.abortTransmit()
            _ = finish("立刻停止", expectNotice: true, cutShort: true)
        }
        model.notice = nil

        // 5. 還沒開始送就取消。先是按下發射馬上又按停止；再來讓 PTT 慢一點，等第一張已經取走（位置移到第二張）、還在等 PTT 時取消
        model.selectImage(0)
        begin()
        model.stopTransmit()
        Demo.spin(0.5)
        if model.txPhase != .idle || model.imageIndex != 0 { problems.append("按下發射馬上取消：位置跑到第 \(model.imageIndex + 1) 張") }
        ptt.pressDelay = 0.6
        begin()
        if Demo.wait(timeout: 10, until: { model.txPhase == .starting && model.imageIndex == 1 }) {
            model.stopTransmit()
            if model.txPhase != .idle || model.imageIndex != 0 { problems.append("等 PTT 的時候取消：取走的第一張沒有退回去（位置在第 \(model.imageIndex + 1) 張）") }
        } else {
            problems.append("等 PTT 的時候取消：沒有等到「第一張已經取走、PTT 還沒按好」的時刻")
        }
        ptt.pressDelay = 0
        _ = Demo.wait(timeout: 10) { model.txPhase == .idle }
        Demo.spin(1.0)   // 等那一次慢的 PTT 按下、放開都做完
        if ptt.take().last == true { problems.append("還沒開始送就取消：PTT 還按著") }
        _ = sent.take()
        model.notice = nil
        details.append("還沒開始送就取消，第一張沒有被跳過")

        // 6. 循環播放：送完第四張再從第一張來，不會自己停
        settings.loopImages = true
        model.selectImage(0)
        begin()
        if Demo.wait(timeout: 20, until: { model.txPhase == .idle || model.txFramesSent >= 5 }), model.txPhase == .transmitting {
            model.stopTransmit()
            order = finish("循環播放")
            if Array(order.prefix(5)) != [0, 1, 2, 3, 0] { problems.append("循環播放：解回來的是第 \(text(order)) 張，預期 1、2、3、4、1…") }
            details.append("循環播放時送了第 \(text(order)) 張，按停止才結束")
        } else {
            problems.append("循環播放：送不到五張就停了")
            _ = finish("循環播放")
        }
        settings.loopImages = false

        // 7. 只選一張：送一張就停
        if model.openImages([folder.appendingPathComponent(fileNames[1])]) != 1 || !Demo.wait(timeout: 10, until: { model.canTransmit }) {
            problems.append("只選一張：沒有來源畫面")
        } else {
            begin()
            order = finish("只選一張")
            if order != [1] || model.txFramesSent != 1 { problems.append("只選一張：送出 \(model.txFramesSent) 張，解回來的是第 \(text(order)) 張") }
            details.append("只有一張時送一張就停")
        }

        // 8. 讀不到的檔案：排在最前面的在預覽時就拿掉；排在中間的在輪到它時拿掉，其餘的照送
        let mixed = folder.appendingPathComponent("mixed", isDirectory: true)
        try? FileManager.default.createDirectory(at: mixed, withIntermediateDirectories: true)
        writeText("壞掉的圖片", to: mixed.appendingPathComponent("a-broken.png"))
        writeText("壞掉的圖片", to: mixed.appendingPathComponent("c-broken.png"))
        try? FileManager.default.copyItem(at: folder.appendingPathComponent(fileNames[0]), to: mixed.appendingPathComponent("b.png"))
        try? FileManager.default.copyItem(at: folder.appendingPathComponent(fileNames[3]), to: mixed.appendingPathComponent("d.png"))
        if model.openImages([mixed]) != 4 { problems.append("讀不到的檔案：一開始不是四個檔案") }
        if Demo.wait(timeout: 10, until: { model.canTransmit && model.imageFiles.count == 3 }), model.notice?.contains("a-broken.png") == true {
            model.notice = nil
            begin()
            order = finish("讀不到的檔案", expectNotice: true)
            if order != [0, 3] || model.imageFiles.map(\.lastPathComponent) != ["b.png", "d.png"] || model.notice?.contains("c-broken.png") != true {
                problems.append("讀不到的檔案：解回來的是第 \(text(order)) 張（預期 1、4），序列剩 \(model.imageFiles.map(\.lastPathComponent).joined(separator: "、"))，"
                    + "訊息「\(model.notice ?? "無")」")
            }
            details.append("讀不到的兩個檔案從序列裡拿掉，其餘兩張照送")
        } else {
            problems.append("讀不到的檔案：排在最前面的壞檔沒有在預覽時被拿掉（序列 \(model.imageFiles.count) 個，訊息「\(model.notice ?? "無")」）")
        }

        // 9. 上次選的那一批：設定裡記著路徑，下次啟動時自動帶回來（已經不在的檔案略過）
        let remembered = AppSettings(store: nil)
        remembered.sourceKind = .images
        remembered.imagePaths = fileNames.map { folder.appendingPathComponent($0).path } + [folder.appendingPathComponent("不見了.png").path]
        let again = AppModel(settings: remembered, live: true)
        again.start()
        defer { again.shutdown() }
        if again.imageFiles.map(\.lastPathComponent) != fileNames || !Demo.wait(timeout: 10, until: { again.canTransmit }) {
            problems.append("啟動時沒有把上次選的圖片帶回來（\(again.imageFiles.count) 張）")
        } else {
            details.append("上次選的四張啟動時自動帶回來")
        }
        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
    }

    // MARK: 畫布

    /// CGImage 原本的 RGB 位元組（用 NBTV.image(fromRGB:) 做出來的影像：96×72 或 192×144）。
    private static func bytes(of image: CGImage?) -> Data? {
        guard let data = image?.dataProvider?.data as Data?, NBTV.pictureSize(ofRGB: data) != nil else { return nil }
        return data
    }

    /// 兩張畫面（一樣大：96×72 或 192×144）在指定的那幾列平均每個值差多少。
    private static func difference(_ a: Data, _ b: Data, rows: Range<Int>) -> Double {
        guard a.count == b.count, let size = NBTV.pictureSize(ofRGB: a) else { return 255 }
        let range = (rows.lowerBound * size.width * 3)..<(rows.upperBound * size.width * 3)
        guard !range.isEmpty, range.upperBound <= a.count else { return 255 }
        return difference(a.subdata(in: range), b.subdata(in: range))
    }

    /// 畫布：印在送出畫面上的字。字帶只蓋住上緣或下緣的幾列、其他地方一個位元組都不動；字盡量大，放不下就縮、再拆成兩行；
    /// 沒有字就沒有畫布；印好字的畫面經過編碼、接收之後字帶還在。
    private static func testCanvas(_ image: Data) {
        let name = "畫布：印在送出畫面上的字"
        var problems: [String] = []
        let gray = Data(repeating: 128, count: NBTV.rgbBytes)
        let width = NBTV.imageWidth, height = NBTV.imageHeight
        /// 那幾列裡很亮（字）與很暗（字帶）的像素各有幾個
        func count(_ rgb: Data, rows: Range<Int>) -> (bright: Int, dark: Int) {
            var bright = 0, dark = 0
            for index in (rows.lowerBound * width)..<(rows.upperBound * width) {
                let value = Int(rgb[3 * index]) + Int(rgb[3 * index + 1]) + Int(rgb[3 * index + 2])
                if value > 3 * 225 { bright += 1 } else if value < 3 * 70 { dark += 1 }
            }
            return (bright, dark)
        }
        var details: [String] = []
        for position in [CanvasPosition.top, .bottom] {
            let label = position == .top ? "上緣" : "下緣"
            guard let layer = CanvasLayer(style: CanvasStyle(text: "CQ N0CALL", position: position)) else {
                problems.append("\(label)：做不出圖層")
                continue
            }
            let stamped = layer.apply(to: gray)
            let band = layer.rows
            if position == .top ? band.lowerBound != 0 : band.upperBound != height { problems.append("\(label)：字帶不在\(label)（第 \(band.lowerBound)–\(band.upperBound - 1) 列）") }
            if band.count < 12 || band.count > 24 { problems.append("\(label)：字帶高 \(band.count) 列") }
            if layer.lines != ["CQ N0CALL"] || layer.fontSize < 12 { problems.append("\(label)：排成 \(layer.lines)、字級 \(layer.fontSize)") }
            // 字帶以外一個位元組都不能動
            let outside = position == .top ? band.upperBound..<height : 0..<band.lowerBound
            if difference(stamped, gray, rows: outside) != 0 { problems.append("\(label)：字帶以外的畫面被改了") }
            let inside = count(stamped, rows: band)
            if inside.bright < 150 || inside.dark < band.count * width / 2 { problems.append("\(label)：字帶裡亮的 \(inside.bright) 點、暗的 \(inside.dark) 點") }
            if position == .top { details.append("「CQ N0CALL」字級 \(layer.fontSize)、字帶 \(band.count) 列（亮 \(inside.bright) 點）") }
        }
        // 沒有字：沒有畫布
        if CanvasLayer(style: CanvasStyle(text: "   ", position: .top)) != nil { problems.append("只有空白也做出了圖層") }
        // 一行放不下就換行，包括沒有空白的長字串及中文。
        if let long = CanvasLayer(style: CanvasStyle(text: "CQ CQ CQ DE N0CALL", position: .top)) {
            // 兩行的字不能大到把畫面蓋掉一半：字帶最多佔畫面高度的四成
            if long.lines.count != 2 || long.fontSize < CanvasLayer.minimumFontSize || long.fontSize > CanvasLayer.wrapBelowFontSize
                || long.rows.count > height * 2 / 5 {
                problems.append("長的字排成 \(long.lines)、字級 \(long.fontSize)、字帶 \(long.rows.count) 列")
            }
            details.append("「CQ CQ CQ DE N0CALL」拆成\(long.lines.map { "「\($0)」" }.joined(separator: "與"))、字級 \(long.fontSize)、字帶 \(long.rows.count) 列")
        } else {
            problems.append("長的字做不出圖層")
        }
        for sample in ["ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789", String(repeating: "這是短波測試", count: 6)] {
            for picture in [PictureSize.standard, PictureSize(width: 192, height: 144), PictureSize(width: 288, height: 216)] {
                guard let layer = CanvasLayer(style: CanvasStyle(text: sample, position: .bottom), size: picture) else {
                    problems.append("長字串做不出圖層")
                    continue
                }
                if layer.lines.count < 2 || layer.lines.joined() != sample || layer.rows.upperBound != picture.height {
                    problems.append("長字串應完整換行：\(layer.lines)")
                }
            }
        }
        // 中文也可以
        if let chinese = CanvasLayer(style: CanvasStyle(text: "CQ 台灣", position: .top)) {
            if count(chinese.apply(to: gray), rows: chinese.rows).bright < 100 { problems.append("中文字沒有印出來") }
        } else {
            problems.append("中文字做不出圖層")
        }
        // 設定：關著、或沒有字的時候沒有畫布；第一次打開而還沒有字，先填「CQ 呼號」
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        let model = AppModel(settings: settings, live: false)
        if settings.canvasStyle != nil || model.applyCanvas(to: image) != image { problems.append("畫布關著的時候畫面也被改了") }
        model.setCanvasEnabled(true)
        if settings.canvasText != "CQ N0CALL" || settings.canvasStyle == nil { problems.append("打開畫布之後的字是「\(settings.canvasText)」") }
        let stamped = model.applyCanvas(to: image)
        if stamped == image { problems.append("打開畫布之後畫面沒有變") }
        settings.canvasText = "  "
        if settings.canvasStyle != nil || model.applyCanvas(to: image) != image { problems.append("只有空白的時候畫面也被改了") }
        settings.canvasText = "CQ N0CALL"

        // 印好字的畫面經過每個模式的編碼與接收：字帶那幾列要比較像印了字的，而不是沒印字的原圖
        if let layer = CanvasLayer(style: CanvasStyle(text: "CQ N0CALL", position: .top)) {
            var worst = ""
            for mode in Modes.menuOrder {
                let tx = CoreTransmitter()
                tx.setMode(mode.id)
                tx.setCallsign("N0CALL")
                // 畫面比較大的模式（15）：同一張圖放大，字照那個大小重新印
                var layer = layer, image = image, stamped = stamped
                if mode.largePicture {
                    guard let big = Demo.enlarge(image, to: mode.pictureSize),
                          let bigLayer = CanvasLayer(style: layer.style, size: mode.pictureSize) else {
                        problems.append("\(mode.name)：做不出 \(mode.pictureSize.text) 的圖層")
                        continue
                    }
                    (layer, image, stamped) = (bigLayer, big, bigLayer.apply(to: big))
                }
                guard let frame = tx.encode(rgb: stamped) else {
                    problems.append("\(mode.name)：印了字的畫面編不出來")
                    continue
                }
                let audio = Demo.silence(seconds: 0.3) + frame.samples + tx.finish() + Demo.silence(seconds: 0.5)
                guard let received = Demo.receive(audio).flatMap(\.frames).last(where: { $0.decoded })?.rgb else {
                    problems.append("\(mode.name)：印了字的畫面沒有收到")
                    continue
                }
                let toStamped = difference(received, stamped, rows: layer.rows), toPlain = difference(received, image, rows: layer.rows)
                if toStamped >= toPlain / 2 { problems.append(String(format: "%@：字帶和印了字的差 %.1f、和原圖差 %.1f", mode.name, toStamped, toPlain)) }
                worst += String(format: "%@%@ %.1f／%.1f", worst.isEmpty ? "" : "、", mode.name, toStamped, toPlain)
            }
            details.append("收到的字帶和「印了字的／沒印字的」平均差：\(worst)")
        }
        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
    }

    /// 畫布與輸出音量在真的發射流程裡（app 的狀態物件、模擬的音訊輸出、記錄用的 PTT）：
    ///   * 右側欄的預覽就是印好字的樣子，和「原來的畫面疊上圖層」逐位元相同
    ///   * 送出去的第一張解回來，字帶那幾列像印了字的
    ///   * 發射中把輸出音量調低 20 dB，送出去的訊號立刻跟著小 20 dB（要能一邊發射一邊看著電台的 ALC 調）
    private static func testCanvasOnAir(_ image: Data) {
        let name = "畫布與輸出音量：經過整個發射流程"
        let seconds = 2
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-canvas-\(getpid()).mp4")
        defer { try? FileManager.default.removeItem(at: url) }
        guard let cg = NBTV.image(fromRGB: image), Demo.makeVideo(at: url, from: cg, seconds: seconds, fps: 10) else {
            report(name, false, "示範影片做不出來")
            return
        }
        setenv("NBTV_NO_DEVICES", "1", 1)   // 狀態物件啟動時不開輸入裝置與鏡頭
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.sourceKind = .video
        settings.loopVideo = false
        settings.txModeID = 12
        settings.outputLevelDb = -6
        let ptt = RecordingPTT()
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let sent = SampleCollector()
        model.debugUseSimulatedOutput { sent.append($0) }
        model.start()
        defer { model.shutdown() }
        var opened: Bool?
        model.openVideo(url) { opened = $0 }
        guard Demo.wait(timeout: 10, until: { opened != nil }), opened == true, Demo.wait(timeout: 10, until: { model.canTransmit }),
              Demo.wait(timeout: 5, until: { model.sourcePreview != nil }), let plain = bytes(of: model.sourcePreview) else {
            report(name, false, "影片開不起來，或一直沒有來源畫面")
            return
        }
        var problems: [String] = []
        // 打開畫布：預覽換成印好字的（影片停在開頭，來源的畫面沒有變）
        model.setCanvasEnabled(true)
        guard let layer = CanvasLayer(style: CanvasStyle(text: "CQ N0CALL", position: .top)),
              Demo.wait(timeout: 5, until: { bytes(of: model.sourcePreview) != plain }), let preview = bytes(of: model.sourcePreview) else {
            report(name, false, "打開畫布之後預覽沒有變")
            return
        }
        let stamped = layer.apply(to: plain)
        if preview != stamped { problems.append(String(format: "預覽不是「原來的畫面疊上字」（平均差 %.2f）", difference(preview, stamped))) }
        // 換到下緣：預覽跟著換
        settings.canvasPosition = .bottom
        if !Demo.wait(timeout: 5, until: { bytes(of: model.sourcePreview) != preview }) { problems.append("改成印在下緣之後預覽沒有變") }
        settings.canvasPosition = .top
        _ = Demo.wait(timeout: 5) { bytes(of: model.sourcePreview) == stamped }

        // 發射：送完第一張就把輸出音量調低 20 dB
        _ = sent.take()
        model.startTransmit()
        let firstSent = Demo.wait(timeout: 15) { model.txFramesSent >= 1 || model.txPhase == .idle }
        if !firstSent || model.txPhase == .idle { problems.append("發射沒有送出第一張") }
        settings.outputLevelDb = -26
        if !Demo.wait(timeout: 25, until: { model.txPhase == .idle }) {
            problems.append("影片播完之後沒有自動停止")
            model.stopTransmit()
            _ = Demo.wait(timeout: 10) { model.txPhase == .idle }
        }
        let samples = sent.take()
        let frames = Demo.receive(samples + Demo.silence(seconds: 0.5)).flatMap(\.frames).filter { $0.decoded }
        var detail = ""
        if let first = frames.first?.rgb {
            let toStamped = difference(first, stamped, rows: layer.rows), toPlain = difference(first, plain, rows: layer.rows)
            if toStamped >= toPlain / 2 { problems.append(String(format: "送出去的第一張：字帶和印了字的差 %.1f、和沒印字的差 %.1f", toStamped, toPlain)) }
            detail = String(format: "送出 %d 張，第一張的字帶和「印了字的／沒印字的」平均差 %.1f／%.1f", model.txFramesSent, toStamped, toPlain)
        } else {
            problems.append("送出去的畫面一張都解不回來")
        }
        // 音量：第一張（開頭 0.3 秒靜音之後）是 −6 dB 時送的，最後一張是 −26 dB 時送的
        func level(_ range: Range<Int>) -> Double {
            guard range.lowerBound >= 0, range.upperBound <= samples.count, !range.isEmpty else { return -200 }
            return 10 * log10(max(Demo.power(Array(samples[range])), 1e-20))
        }
        let rate = NBTV.sampleRate
        let early = level(Int(0.45 * Double(rate))..<Int(1.15 * Double(rate)))
        let late = level((samples.count - Int(0.9 * Double(rate)))..<(samples.count - Int(0.4 * Double(rate))))
        if abs((early - late) - 20) > 3 { problems.append(String(format: "發射中把音量調低 20 dB，送出去的訊號只差 %.1f dB（%.1f → %.1f dBFS）", early - late, early, late)) }
        detail += String(format: "；輸出音量 −6 → −26 dB，送出去的訊號 %.1f → %.1f dBFS", early, late)
        report(name, problems.isEmpty, problems.isEmpty ? detail : problems.joined(separator: "；"))
    }

    // MARK: 同時送語音

    /// 內附的立體聲 AAC 在偶數秒有聲、奇數秒靜音。直接透過影片檔發射，不注入麥克風樣本。
    private static func testMovieAudioBoundary() {
        let name = "影片音軌：在音軌結尾定位與循環"
        guard let url = Bundle.main.url(forResource: "voice-track", withExtension: "mp4") else {
            return report(name, false, "找不到測試影片")
        }
        let video = VideoFileSource()
        defer { video.close() }
        var opened: Bool?
        video.open(url) { opened = $0 }
        guard Demo.wait(timeout: 10, until: { opened != nil }), opened == true, let track = video.audioTrack else {
            return report(name, false, "無法開啟測試音軌")
        }
        let input = MovieVoiceInput(), end = track.timeRange.end.seconds
        var tick = ProcessInfo.processInfo.systemUptime, generation = 0
        func pull(_ position: Double) throws -> [Float] {
            tick += 0.05
            return try input.pull(track: track, position: position, generation: generation, now: tick)
        }
        do {
            // 包含正好停在結尾，以及畫面繼續播放但音軌已經結束的情況。
            for position in [end, end + 0.2] {
                generation += 1
                _ = try pull(position)
                let paused = try pull(position)
                let beyond = try pull(position + 0.05)
                guard !paused.isEmpty, beyond.count == NBTV.sampleRate / 20,
                      paused.allSatisfy({ $0 == 0 }), beyond.allSatisfy({ $0 == 0 }) else {
                    return report(name, false, "停在音軌結尾或超過結尾時應補靜音")
                }
                generation += 1
                _ = try pull(0.15)
                let resumed = try pull(0.20)
                guard resumed.count == NBTV.sampleRate / 20, Demo.power(resumed) > 1e-4 else {
                    return report(name, false, "回到開頭後沒有接回影片音軌")
                }
            }
        } catch { return report(name, false, String(describing: error)) }
        report(name, true, "在結尾與結尾後均持續送靜音，兩次回到開頭都接回音軌")
    }

    private static func testMovieAudio(_ image: Data, layout: VoiceLayout) {
        let name = "影片音軌：定位、循環、\(layout.title) 收發與無音軌影片"
        guard Voice.available else { return report(name, nil, "未建置語音編解碼器") }
        guard let url = Bundle.main.url(forResource: "voice-track", withExtension: "mp4") else {
            return report(name, false, "找不到測試影片")
        }
        setenv("NBTV_NO_DEVICES", "1", 1)
        let settings = AppSettings(store: nil), ptt = RecordingPTT(), air = SampleCollector()
        settings.callsign = "N0CALL"
        settings.sourceKind = .video
        settings.loopVideo = true
        settings.txModeID = layout == .hfSplitV2 ? 14 : 3
        settings.outputLevelDb = 0
        settings.voiceEnabled = true
        settings.voiceLayout = layout
        settings.voiceSource = .video
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        model.debugUseSimulatedOutput { air.append($0) }
        model.start()
        defer { model.shutdown() }
        func open(_ file: URL) -> Bool {
            var ok: Bool?
            model.openVideo(file, autoplay: false) { ok = $0 }
            return Demo.wait(timeout: 10) { ok != nil } && ok == true && Demo.wait(timeout: 5) { model.canTransmit }
        }
        guard open(url), model.voiceWithTransmit else { return report(name, false, "無法以影片音軌發射") }
        // 從檔案後段開始發射，越過結尾再從頭播。兩段有聲之間是靜音。
        model.scrubVideo(to: 4.1, editing: false)
        guard Demo.wait(timeout: 3, until: { abs(model.videoPosition - 4.1) < 0.1 }) else { return report(name, false, "無法定位影片") }
        model.startTransmit()
        var loudBeforeLoop = false, quietBeforeLoop = false, loudAfterLoop = false
        var meterPeakDb = -120.0
        let played = Demo.wait(timeout: 15) {
            guard model.voiceTxOn, let db = model.voiceTxLevelDb else { return false }
            meterPeakDb = max(db, meterPeakDb)
            let t = model.videoPosition
            if (4.25..<4.90).contains(t), db > -35 { loudBeforeLoop = true }
            if (5.25..<5.90).contains(t), db < -65 { quietBeforeLoop = true }
            if loudBeforeLoop, (0.25..<0.90).contains(t), db > -35 { loudAfterLoop = true }
            return loudAfterLoop && t > 2.5
        }
        guard !model.canPausePicture else { return report(name, false, "影片音軌不應提供發射中暫停影像") }
        model.toggleVideoPlayback()
        let pausedAt = model.videoPosition
        let paused = Demo.wait(timeout: 3) { !model.videoPlaying && (model.voiceTxLevelDb ?? 0) < -65 }
        let stayed = abs(model.videoPosition - pausedAt) < 0.15
        model.toggleVideoPlayback()
        let resumed = Demo.wait(timeout: 3) { model.videoPosition > pausedAt + 0.15 && (model.voiceTxLevelDb ?? -120) > -35 }
        model.stopTransmit()
        guard Demo.wait(timeout: 10, until: { model.txPhase == .idle }) else { return report(name, false, "發射未正常收尾") }
        guard let rx = VoiceReceiver(layout: layout) else { return report(name, false, "無法建立接收器") }
        let captured = air.take() + Demo.silence(seconds: 1)
        var decoded = [Float](), synced = false
        for index in stride(from: 0, to: captured.count, by: 960) {
            decoded += rx.process(Array(captured[index..<min(index + 960, captured.count)]))
            synced = synced || rx.status.synced
        }
        // 畫面是放慢、搬到高頻段的：用照同一種版面收的接收機（平常的接收機收不到）
        let pictureReceiver = CoreReceiver()
        pictureReceiver.setReceiveFamily(layout.receiveFamily)
        pictureReceiver.setDuplex(layout)
        let pictures = Demo.receive(captured, receiver: pictureReceiver).flatMap(\.frames).filter { $0.decoded && $0.modeID == settings.txModeID }
        let sentEnd = rx.status.oversEnded == 1
        guard played, loudBeforeLoop, quietBeforeLoop, paused, stayed, resumed, synced, !pictures.isEmpty, meterPeakDb <= -27,
              decoded.count > NBTV.sampleRate, Demo.power(decoded) > 1e-6, sentEnd else {
            return report(name, false, "循環前後有聲=\(loudBeforeLoop)/\(loudAfterLoop)，原檔靜音=\(quietBeforeLoop)，暫停/續播=\(paused && stayed)/\(resumed)，同步=\(synced)，收圖=\(pictures.count)，音軌表頭最高 \(meterPeakDb) dBFS，解碼=\(decoded.count) 個取樣，送出完整結束標記=\(sentEnd)，接收回報=\(rx.status.oversEnded)，\(model.notice ?? "")")
        }
        let silent = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-no-track-\(getpid()).mp4")
        defer { try? FileManager.default.removeItem(at: silent) }
        guard let picture = NBTV.image(fromRGB: image), Demo.makeVideo(at: silent, from: picture, seconds: 2, fps: 2),
              open(silent), !model.voiceWithTransmit else { return report(name, false, "無音軌影片誤啟用語音") }
        model.startTransmit()
        guard Demo.wait(timeout: 8, until: { model.txFramesSent >= 1 }) else { return report(name, false, "無音軌影片未送出畫面") }
        let pictureOnly = !model.voiceTxOn && model.notice == L("這部影片沒有音軌，這次只送畫面")
        model.stopTransmit()
        let stopped = Demo.wait(timeout: 8) { model.txPhase == .idle }
        report(name, pictureOnly && stopped, String(format: "收到 %d 張圖片並解出 %.2f 秒影片語音，音軌表頭最高 %.2f dBFS，送出一個完整結束標記，接收回報 %d 次；無音軌影片只送畫面", pictures.count, Double(decoded.count) / Double(NBTV.sampleRate), meterPeakDb, rx.status.oversEnded))
    }

    private static func testMovieVoiceLevel() {
        let name = "影片音軌：過大音量進入 RADE 前自動衰減"
        guard Voice.available else { return report(name, nil, "未建置語音編解碼器") }
        let speech = speechLike(seconds: 1.2)
        for layout in [VoiceLayout.standard, .hfSplitV2] {
            let modeID = layout == .hfSplitV2 ? 11 : 3
            for scale: Float in [0.1, 8] {
                let pcm = speech.map { $0 * scale }
                guard let movie = VoiceSender(layout: layout, modeID: modeID), let mic = VoiceSender(layout: layout, modeID: modeID) else {
                    return report(name, false, "無法建立發射機")
                }
                let fromMovie = movie.process(pcm, source: .video) + movie.finish()
                let peak = movie.takeMoviePeak()
                guard peak > 0, 20 * log10(Double(peak)) <= -27 else {
                    return report(name, false, "影片編碼輸入峰值超出預期，線性振幅為 \(peak)")
                }
                let trim = Float(pow(10.0, -5.0 / 20))
                let referencePCM = pcm.map { $0 * trim }
                let fromMic = mic.process(referencePCM, source: .microphone) + mic.finish()
                guard !fromMovie.isEmpty, fromMovie.count == fromMic.count else {
                    return report(name, false, "影片處理改變了發射長度")
                }
                let error = zip(fromMovie, fromMic).reduce(0.0) { sum, pair in
                    let difference = Double(pair.0 - pair.1)
                    return sum + difference * difference
                } / Double(fromMovie.count)
                guard scale < 1 ? error < 1e-10 : error > 1e-6 else {
                    return report(name, false, "版面 \(layout.title)，來源倍率 \(scale)，影片與麥克風的波形均方差 \(error)")
                }
            }
        }
        report(name, true, "FM 與短波的低音量影片均衰減 5 dB，高音量輸入另有保護，發射長度相同")
    }

    /// 像語音的測試聲音（48 kHz）：基頻慢慢起伏的一串諧波，音量一陣一陣的。內容不重要，要的是有東西可以編。
    private static func speechLike(seconds: Double) -> [Float] {
        let rate = Double(NBTV.sampleRate)
        var phase = 0.0
        return (0..<Int(seconds * rate)).map { n in
            let t = Double(n) / rate
            phase += (130 + 30 * sin(2 * .pi * 0.7 * t)) / rate
            var v = 0.0
            for harmonic in 1...12 { v += sin(2 * .pi * Double(harmonic) * phase) / Double(harmonic) }
            return Float(0.25 * v * (0.55 + 0.45 * sin(2 * .pi * 2.3 * t)))
        }
    }

    // MARK: 解錄音檔、語音來源跟著發射來源

    /// 切到鏡頭或圖片序列時，語音來源換成麥克風（這兩種來源沒有影片音軌）；換回影片檔時不自動換回去。
    private static func testVoiceSourceSwitch() {
        let name = "切到鏡頭或圖片序列時，語音來源換成麥克風"
        let settings = AppSettings(store: nil)
        settings.sourceKind = .video
        settings.voiceSource = .video
        let model = AppModel(settings: settings, live: false)
        defer { model.shutdown() }
        var problems: [String] = []
        model.setSourceKind(.camera)
        if settings.voiceSource != .microphone { problems.append("切到鏡頭之後，語音來源還是影片音軌") }
        model.setSourceKind(.video)
        if settings.voiceSource != .microphone { problems.append("切回影片檔時不應該自動換回影片音軌") }
        settings.voiceSource = .video
        model.setSourceKind(.images)
        if settings.voiceSource != .microphone { problems.append("切到圖片序列之後，語音來源還是影片音軌") }
        model.setSourceKind(.video)
        settings.voiceSource = .microphone
        model.setSourceKind(.camera)
        if settings.voiceSource != .microphone { problems.append("原本就是麥克風：切到鏡頭之後應該還是麥克風") }
        // 來源沒有改變（已經是鏡頭又按一次鏡頭）：語音來源不動
        settings.voiceSource = .video
        model.setSourceKind(.camera)
        if settings.voiceSource != .video { problems.append("來源沒有改變時，不應該動語音來源") }
        report(name, problems.isEmpty, problems.isEmpty ? "鏡頭、圖片序列 → 麥克風；回到影片檔維持麥克風" : problems.joined(separator: "；"))
    }

    /// 測試用：把 48 kHz 的音訊照指定的格式寫成 WAV（取樣率、聲道數、位元數；32 位元寫成浮點）。每個聲道內容相同。
    private static func writeTestWAV(_ audio: [Float], to url: URL, rate: Int, channels: Int, bits: Int) throws {
        var pcm = audio
        if rate != NBTV.sampleRate {
            guard let resampler = StreamResampler(from: Double(NBTV.sampleRate), to: Double(rate)) else {
                throw NSError(domain: "selftest", code: 1, userInfo: [NSLocalizedDescriptionKey: "無法轉換取樣率"])
            }
            pcm = resampler.process(audio + Demo.silence(seconds: 0.1))
        }
        let bytes = bits / 8, size = pcm.count * channels * bytes
        var data = Data()
        data.reserveCapacity(44 + size)
        func put32(_ value: UInt32) { withUnsafeBytes(of: value.littleEndian) { data.append(contentsOf: $0) } }
        func put16(_ value: UInt16) { withUnsafeBytes(of: value.littleEndian) { data.append(contentsOf: $0) } }
        data.append(contentsOf: Array("RIFF".utf8)); put32(UInt32(36 + size))
        data.append(contentsOf: Array("WAVEfmt ".utf8)); put32(16)
        put16(bits == 32 ? 3 : 1); put16(UInt16(channels)); put32(UInt32(rate)); put32(UInt32(rate * channels * bytes))
        put16(UInt16(channels * bytes)); put16(UInt16(bits))
        data.append(contentsOf: Array("data".utf8)); put32(UInt32(size))
        for x in pcm {
            let v = max(-1, min(1, x))
            for _ in 0..<channels {
                switch bits {
                case 16: put16(UInt16(bitPattern: Int16((v * 32767).rounded())))
                case 24:
                    let i = Int32((v * 8_388_607).rounded())
                    data.append(UInt8(truncatingIfNeeded: i)); data.append(UInt8(truncatingIfNeeded: i >> 8)); data.append(UInt8(truncatingIfNeeded: i >> 16))
                default: put32(v.bitPattern)
                }
            }
        }
        try data.write(to: url)
    }

    /// 測試用：用系統的寫檔方式寫 AIFF、FLAC 這類（照副檔名決定格式）。
    private static func writeTestAudioFile(_ audio: [Float], to url: URL, rate: Int, settings extra: [String: Any]) throws {
        var pcm = audio
        if rate != NBTV.sampleRate, let resampler = StreamResampler(from: Double(NBTV.sampleRate), to: Double(rate)) {
            pcm = resampler.process(audio + Demo.silence(seconds: 0.1))
        }
        var settings: [String: Any] = [AVSampleRateKey: Double(rate), AVNumberOfChannelsKey: 1]
        settings.merge(extra) { $1 }
        let file = try AVAudioFile(forWriting: url, settings: settings, commonFormat: .pcmFormatFloat32, interleaved: false)
        guard let buffer = AVAudioPCMBuffer(pcmFormat: file.processingFormat, frameCapacity: AVAudioFrameCount(pcm.count)) else {
            throw NSError(domain: "selftest", code: 2, userInfo: [NSLocalizedDescriptionKey: "無法配置緩衝區"])
        }
        buffer.frameLength = AVAudioFrameCount(pcm.count)
        pcm.withUnsafeBufferPointer { buffer.floatChannelData![0].update(from: $0.baseAddress!, count: pcm.count) }
        try file.write(from: buffer)
    }

    /// 解錄音檔：錄下來的空中訊號（各種格式的聲音檔、整個資料夾）交給 app，直接解出畫面與語音。
    ///   * 不同取樣率、聲道數、位元數的 WAV，以及 AIFF、FLAC：每一張都解得出來，進「最近收到」，時間照錄音的時間
    ///   * 選的發射模式是短波的，FM 的錄音照樣解得出來（解錄音檔時搜尋全部的模式）；資料夾裡不是聲音檔的略過、讀不了的說明原因
    ///   * 和語音一起送的錄音：無論發射語音開關，畫面與語音都解得出來，語音存成 WAV、時間和錄音對得上；沒開時說明
    ///   * 解的時候不能發射；按停止之後排著的不再解
    private static func testRecordings(_ coffee: Data, _ rocket: Data) {
        let name = "解錄音檔：各種格式、畫面進「最近收到」、語音存成 WAV、停止、解的時候不能發射"
        let manager = FileManager.default
        let folder = manager.temporaryDirectory.appendingPathComponent("nbtv-selftest-recordings-\(getpid())", isDirectory: true)
        try? manager.removeItem(at: folder)
        try? manager.createDirectory(at: folder, withIntermediateDirectories: true)
        defer { try? manager.removeItem(at: folder) }
        var problems: [String] = []
        var details: [String] = []
        let rate = Double(NBTV.sampleRate)
        var seed: UInt32 = 12345
        /// 錄音裡一直有的一點點雜訊（約 −50 dBFS），不是完全的數位靜音
        func noise(_ count: Int) -> [Float] {
            (0..<count).map { _ in
                seed = seed &* 1_664_525 &+ 1_013_904_223
                return (Float(seed >> 8) / Float(1 << 24) - 0.5) * 0.01
            }
        }
        /// 一段錄音：前面 lead 秒、後面一秒只有雜訊，中間是 count 張（模式 modeID）。duplex 不是 nil 時畫面放慢、搬到上面，
        /// 另外加上 RADE 的語音（和平常發射時一樣兩者相加）。
        let lead = 1.3
        func recording(modeID: Int, count: Int, duplex: VoiceLayout? = nil) -> (audio: [Float], frameSeconds: Double)? {
            guard let mode = Modes.find(modeID) else { return nil }
            let tx = CoreTransmitter()
            guard tx.setMode(modeID) else { return nil }
            tx.setCallsign("N0CALL")
            if let duplex, !tx.setDuplex(duplex, modeID: modeID) { return nil }
            let images = [coffee, rocket].compactMap { Demo.enlarge($0, to: mode.pictureSize) }
            guard images.count == 2 else { return nil }
            var signal: [Float] = []
            for index in 0..<count {
                guard let frame = tx.encode(rgb: images[index % 2]) else { return nil }
                signal += frame.samples
            }
            signal += tx.finish()
            if let duplex {
                guard let voice = VoiceSender(layout: duplex, modeID: modeID) else { return nil }
                let speech = speechLike(seconds: Double(signal.count) / rate - 0.6)
                var spoken = voice.process(speech, source: .microphone) + voice.finish()
                if spoken.count < signal.count { spoken += [Float](repeating: 0, count: signal.count - spoken.count) }
                if signal.count < spoken.count { signal += [Float](repeating: 0, count: spoken.count - signal.count) }
                for i in 0..<signal.count { signal[i] += spoken[i] }
            }
            let audio = Demo.silence(seconds: lead) + signal + Demo.silence(seconds: 1)
            let hiss = noise(audio.count)
            return (zip(audio, hiss).map { $0 + $1 }, mode.pictureSeconds(groups: 0) * (duplex?.slowFactor ?? 1))
        }
        guard let hf = recording(modeID: 11, count: 3), let fm = recording(modeID: 5, count: 2), let long = recording(modeID: 11, count: 6) else {
            return report(name, false, "做不出測試用的錄音")
        }
        // 檔案最後修改的時刻當成錄完的時候：收到的畫面的時間從這裡往前推
        let recorded = Date(timeIntervalSince1970: 1_796_174_029)   // 2026-12-02 01:13:49 UTC
        do {
            try writeTestWAV(hf.audio, to: folder.appendingPathComponent("01 hf 8k.wav"), rate: 8000, channels: 1, bits: 16)
            try writeTestWAV(hf.audio, to: folder.appendingPathComponent("02 hf 44k stereo 24bit.wav"), rate: 44100, channels: 2, bits: 24)
            try writeTestWAV(hf.audio, to: folder.appendingPathComponent("03 hf float.wav"), rate: 48000, channels: 1, bits: 32)
            try writeTestAudioFile(hf.audio, to: folder.appendingPathComponent("04 hf.aiff"), rate: 22050,
                                   settings: [AVFormatIDKey: kAudioFormatLinearPCM, AVLinearPCMBitDepthKey: 16,
                                              AVLinearPCMIsFloatKey: false, AVLinearPCMIsBigEndianKey: true])
            try writeTestWAV(fm.audio, to: folder.appendingPathComponent("10 fm 12k.wav"), rate: 12000, channels: 1, bits: 16)
            // 檔名裡記著開始的時刻（電台 SD 卡的寫法）：畫面的時間照檔名，不照修改的時刻
            try writeTestWAV(hf.audio, to: folder.appendingPathComponent("20261201_101500.wav"), rate: 8000, channels: 1, bits: 16)
            try Data("RIFF....WAVEjunk".utf8).write(to: folder.appendingPathComponent("broken.wav"))
            try Data("not audio".utf8).write(to: folder.appendingPathComponent("notes.txt"))
        } catch {
            return report(name, false, "寫不出測試用的錄音：\(error.localizedDescription)")
        }
        var flac = true
        do {
            try writeTestAudioFile(hf.audio, to: folder.appendingPathComponent("05 hf.flac"), rate: 48000, settings: [AVFormatIDKey: kAudioFormatFLAC])
        } catch {
            flac = false
            details.append("這台電腦寫不出 FLAC，略過那一個（\(error.localizedDescription)）")
        }
        for file in ["01 hf 8k.wav", "02 hf 44k stereo 24bit.wav", "03 hf float.wav", "04 hf.aiff"] + (flac ? ["05 hf.flac"] : []) + ["10 fm 12k.wav", "20261201_101500.wav", "broken.wav"] {
            try? manager.setAttributes([.modificationDate: recorded], ofItemAtPath: folder.appendingPathComponent(file).path)
        }

        setenv("NBTV_NO_DEVICES", "1", 1)   // 不開輸入裝置與鏡頭
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.txModeID = 11   // 選的是短波的模式：FM 的錄音照樣要解得出來
        let model = AppModel(settings: settings, live: true)
        model.debugUseSimulatedOutput { _ in }
        model.start()
        defer { model.shutdown() }

        // 1. 整個資料夾：照檔名的順序一個一個解；不是聲音檔的不算，讀不了的說明原因
        model.decodeRecordings([folder])
        let total = model.recordingDecode?.total ?? 0
        let expectedFiles = flac ? 8 : 7
        if total != expectedFiles { problems.append("資料夾裡應該有 \(expectedFiles) 個聲音檔要解（文字檔不算），實際是 \(total) 個") }
        if !Demo.wait(timeout: 180, until: { !model.decodingRecording }) {
            model.stopRecordingDecode()
            _ = Demo.wait(timeout: 30, until: { !model.decodingRecording })
            return report(name, false, "資料夾裡的錄音檔三分鐘還沒解完")
        }
        let results = model.recordingDecode?.results ?? []
        let names = results.map(\.name)
        let order = ["01 hf 8k.wav", "02 hf 44k stereo 24bit.wav", "03 hf float.wav", "04 hf.aiff"] + (flac ? ["05 hf.flac"] : []) + ["10 fm 12k.wav", "20261201_101500.wav", "broken.wav"]
        if names != order { problems.append("解的順序不對：\(names.joined(separator: "、"))") }
        for result in results {
            if result.name == "broken.wav" {
                if result.error == nil { problems.append("壞掉的 broken.wav 應該說明讀不了") }
                continue
            }
            if let error = result.error { problems.append("「\(result.name)」讀不了：\(error)") }
            let wanted = result.name.hasPrefix("10") ? 2 : 3
            if result.pictures != wanted { problems.append("「\(result.name)」解出 \(result.pictures) 張，應該是 \(wanted) 張") }
        }
        // 「最近收到」：呼號、幀序號、時間照錄音的時間（錄音的開頭 = 修改時刻往前推錄音的長度；每張送完的那一刻）
        let fromFolder = model.history.filter { $0.callsign == "N0CALL" }
        if fromFolder.count != (flac ? 6 : 5) * 3 + 2 { problems.append("「最近收到」多了 \(fromFolder.count) 張，應該是 \((flac ? 6 : 5) * 3 + 2) 張") }
        let hfSeconds = Double(hf.audio.count) / rate
        let firstEnd = recorded.addingTimeInterval(-hfSeconds + lead + hf.frameSeconds)
        let named = RecordingReader.startTime(fromName: "20261201_101500.wav")
        let hfFrames = model.history.filter { $0.modeID == 11 }
        var worst = 0.0, byName = 0
        for frame in hfFrames {
            let index = Double(max(0, frame.sequence) % 3)
            var difference = abs(frame.time.timeIntervalSince(firstEnd.addingTimeInterval(index * hf.frameSeconds)))
            if let named {
                let fromName = abs(frame.time.timeIntervalSince(named.addingTimeInterval(lead + hf.frameSeconds + index * hf.frameSeconds)))
                if fromName < difference {
                    difference = fromName
                    byName += 1
                }
            }
            worst = max(worst, difference)
        }
        if hfFrames.isEmpty || worst > 0.8 { problems.append(String(format: "收到的時間沒有照錄音的時間（最多差 %.2f 秒）", worst)) }
        if byName != 3 { problems.append("檔名裡記著時刻的那一個（20261201_101500.wav），畫面的時間應該照檔名（照到的有 \(byName) 張，應該是 3 張）") }
        // 檔名裡的時刻：電台 SD 卡的（當地時間）、KiwiSDR 的（UTC）；不像日期的不算
        var local = Calendar(identifier: .gregorian)
        local.timeZone = .current
        let card = RecordingReader.startTime(fromName: "20261127_113349.wav")
        if card != local.date(from: DateComponents(year: 2026, month: 11, day: 27, hour: 11, minute: 33, second: 49)) {
            problems.append("「20261127_113349.wav」應該是當地時間 2026-11-27 11:33:49")
        }
        if RecordingReader.startTime(fromName: "SND.21083.proxy2.kiwisdr.com_2026-11-25T12_48_26Z_7060.00_usb.wav")?.timeIntervalSince1970 != 1_795_610_906 {
            problems.append("KiwiSDR 的檔名應該是 UTC 2026-11-25 12:48:26")
        }
        for wrong in ["notes 2026.wav", "20261340_101010.wav", "20260230_101010.wav", "120261127_113349.wav", "20261127_1133490.wav"]
            where RecordingReader.startTime(fromName: wrong) != nil {
            problems.append("「\(wrong)」裡沒有合理的時刻，不應該當成錄音的開頭")
        }
        let sequences = Set(hfFrames.map(\.sequence))
        if sequences != [0, 1, 2] { problems.append("幀序號應該是 0、1、2，實際是 \(sequences.sorted())") }
        if model.history.filter({ $0.modeID == 5 }).count != 2 { problems.append("FM（模式 5）的錄音應該解出 2 張") }
        if model.decodingRecording || model.txPhase != .idle { problems.append("解完之後應該回到待機") }
        details.append("資料夾 \(results.count) 個檔案（8 kHz、44.1 kHz 立體聲 24 位元、浮點、AIFF\(flac ? "、FLAC" : "")、FM 12 kHz、檔名裡記著時刻的、壞掉的一個）："
                       + "\(fromFolder.count) 張進了「最近收到」，時間照錄音的時間（最多差 \(String(format: "%.2f", worst)) 秒）")
        model.dismissRecordingDecode()

        // 2. 不是錄音檔：說明，不開始
        model.decodeRecordings([folder.appendingPathComponent("notes.txt")])
        if model.recordingDecode != nil || model.notice != L("沒有可以解碼的錄音檔（WAV、AIFF、M4A、MP3、FLAC 等聲音檔）") {
            problems.append("只給文字檔時應該說明沒有錄音檔，而且不開始解")
        }

        // 3. 解的時候不能發射；按了停止，排在後面的不解
        let longURL = folder.appendingPathComponent("long.wav")
        let secondURL = folder.appendingPathComponent("second.wav")
        do {
            try writeTestWAV(long.audio, to: longURL, rate: 48000, channels: 1, bits: 16)
            try writeTestWAV(hf.audio, to: secondURL, rate: 48000, channels: 1, bits: 16)
        } catch { problems.append("寫不出測試用的長錄音") }
        model.notice = nil
        model.decodeRecordings([longURL, secondURL])
        if !model.decodingRecording { problems.append("給了兩個錄音檔，沒有開始解") }
        model.startTransmit()
        if model.txPhase != .idle || model.notice != L("正在解碼錄音檔，解完或按停止之後才能發射") {
            problems.append("解錄音檔的時候按下發射，應該說明不能發射（實際：\(model.notice ?? "沒有說明")）")
        }
        // 等第一個真的開始讀了再按停止（開檔在背景做；還在開檔時按停止是當場結束，見 extreme-recordings）
        if !Demo.wait(timeout: 30, until: { (model.recordingDecode?.progress ?? 0) > 0 }) { problems.append("第一個錄音檔一直沒有開始讀") }
        model.stopRecordingDecode()
        if !Demo.wait(timeout: 60, until: { !model.decodingRecording }) { problems.append("按了停止之後一直沒有停下來") }
        if let decode = model.recordingDecode {
            if decode.results.count != 1 || decode.stopped != L("按了停止") {
                problems.append("按了停止：應該只解了第一個（實際 \(decode.results.count) 個）、說明是按了停止")
            }
        } else {
            problems.append("按了停止之後沒有結果")
        }
        model.dismissRecordingDecode()

        // 4. 和語音一起送的錄音（FM 標準版面、模式 3）：無論發射語音開關，畫面與語音都解得出來，語音存成 WAV
        if Voice.available, let combined = recording(modeID: 3, count: 4, duplex: .standard) {
            let voiceURL = folder.appendingPathComponent("voice.wav")
            do { try writeTestWAV(combined.audio, to: voiceURL, rate: 16000, channels: 1, bits: 16) } catch { problems.append("寫不出和語音一起送的錄音") }
            settings.voiceEnabled = false
            model.decodeRecordings([voiceURL])
            _ = Demo.wait(timeout: 60, until: { !model.decodingRecording })
            let off = model.recordingDecode
            if off?.pictures != 4 || (off?.voiceSeconds ?? 0) < 2 {
                problems.append("關閉發射語音後，接收應自動辨識分頻與語音")
            }
            model.dismissRecordingDecode()
            settings.voiceEnabled = true
            settings.voiceLayout = .standard
            Demo.spin(0.2)
            let before = model.history.count
            model.decodeRecordings([voiceURL])
            _ = Demo.wait(timeout: 60, until: { !model.decodingRecording })
            let on = model.recordingDecode
            let pictures = on?.results.first?.pictures ?? 0
            let voiceSeconds = on?.voiceSeconds ?? 0
            // 對照：同一段訊號（還沒存成檔案的 48 kHz 原樣）直接交給語音的接收端，解得出多少語音
            var direct = 0.0
            if let receiver = VoiceReceiver(layout: .standard) {
                var heard = 0
                for at in stride(from: 0, to: combined.audio.count, by: 960) {
                    heard += receiver.process(Array(combined.audio[at..<min(at + 960, combined.audio.count)])).count
                }
                direct = Double(heard) / rate
            }
            if pictures != 4 { problems.append("和語音一起送的錄音：應該解出 4 張，實際 \(pictures) 張") }
            if voiceSeconds < 2 || abs(voiceSeconds - direct) > 0.4 {
                problems.append(String(format: "和語音一起送的錄音：解出 %.1f 秒的語音，同一段訊號直接解是 %.1f 秒", voiceSeconds, direct))
            }
            let withSpeech = model.history.prefix(max(0, model.history.count - before)).filter { $0.receivedSpeech != nil }.count
            if withSpeech != pictures { problems.append("和語音一起送的畫面要帶著那一段語音（存成影片時用），只有 \(withSpeech) 張有") }
            if let voice = on?.voices.first?.voice {
                let saved = folder.appendingPathComponent("saved-voice.wav")
                var finished: String??
                model.writeRecordingVoice([(voice, saved)]) { finished = .some($0) }
                _ = Demo.wait(timeout: 30, until: { finished != nil })
                if let failure = finished ?? nil { problems.append("語音存不起來：\(failure)") }
                if let data = try? Data(contentsOf: saved), data.count > 44 {
                    let header = data.prefix(44)
                    let rateField = header.subdata(in: 24..<28).withUnsafeBytes { $0.loadUnaligned(as: UInt32.self) }.littleEndian
                    let channelsField = header.subdata(in: 22..<24).withUnsafeBytes { $0.loadUnaligned(as: UInt16.self) }.littleEndian
                    let samples: [Int16] = stride(from: 44, to: data.count - 1, by: 2).map {
                        Int16(bitPattern: UInt16(data[data.startIndex + $0]) | UInt16(data[data.startIndex + $0 + 1]) << 8)
                    }
                    // 語音從錄音的第 1.3 秒開始（加上編解碼器的延遲）：存下來的檔案裡，前面一秒應該是靜音，之後才有聲音
                    let firstLoud = samples.firstIndex { abs(Int($0)) > 300 } ?? samples.count
                    let start = Double(firstLoud) / 16000
                    if header.prefix(4) != Data("RIFF".utf8) || rateField != 16000 || channelsField != 1 {
                        problems.append("存下來的語音不是 16 kHz 單聲道的 WAV")
                    } else if start < lead - 0.05 || start > lead + 1.2 {
                        problems.append(String(format: "存下來的語音在第 %.2f 秒才開始，和錄音（第 %.1f 秒開始講）對不上", start, lead))
                    } else {
                        details.append(String(format: "和語音一起送（FM 標準版面、模式 3，存成 16 kHz）：%d 張、語音 %.1f 秒（同一段訊號直接解 %.1f 秒），存成 WAV 從第 %.2f 秒開始有聲音（錄音裡第 %.1f 秒開始講）",
                                              pictures, voiceSeconds, direct, start, lead))
                    }
                } else {
                    problems.append("存下來的語音檔讀不回來")
                }
            } else {
                problems.append("和語音一起送的錄音：結果裡沒有可以存的語音")
            }
            model.dismissRecordingDecode()
        } else if !Voice.available {
            details.append("這份 app 沒有語音的編解碼器，略過語音的部分")
        } else {
            problems.append("做不出和語音一起送的錄音")
        }
        report(name, problems.isEmpty, (problems.isEmpty ? details : problems).joined(separator: "；"))
    }

    /// 開發用：設了 NBTV_SELFTEST_RECORDINGS=<檔案或資料夾；好幾個用「;」或換行隔開> 時，把那些真的錄音經過 app 解一次（解錄音檔），
    /// 和同一個檔案直接交給普通、FM 標準與窄分頻核心接收機解出的張數比，要一樣多。沒有給就略過。
    private static func testRealRecordings() {
        let name = "真的錄音：經過 app 解與直接解，張數一樣"
        guard let given = ProcessInfo.processInfo.environment["NBTV_SELFTEST_RECORDINGS"], !given.isEmpty else {
            return report(name, nil, "沒有給 NBTV_SELFTEST_RECORDINGS")
        }
        let urls = RecordingReader.files(from: given.split(whereSeparator: { $0 == ";" || $0 == "\n" }).map { URL(fileURLWithPath: String($0)) })
        guard !urls.isEmpty else { return report(name, false, "給的路徑裡沒有錄音檔") }
        setenv("NBTV_NO_DEVICES", "1", 1)
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.txModeID = 11
        let model = AppModel(settings: settings, live: true)
        model.debugUseSimulatedOutput { _ in }
        model.start()
        defer { model.shutdown() }
        let began = Date()
        model.decodeRecordings(urls)
        guard Demo.wait(timeout: 7200, until: { !model.decodingRecording }) else { return report(name, false, "兩小時還沒解完") }
        let appSeconds = Date().timeIntervalSince(began)
        let results = model.recordingDecode?.results ?? []
        var problems: [String] = [], details: [String] = []
        var total = 0, audio = 0.0
        for (url, result) in zip(urls, results) {
            var direct = 0
            var seen = Set<UInt64>()
            if let reader = try? RecordingReader(url: url) {
                let layouts: [VoiceLayout?] = [nil, .standard, .narrow]
                let receivers = layouts.map { layout in
                    let receiver = RadioEngine.makeReceiver()
                    if layout == .standard { receiver.setReceiveFamily(.fm) }
                    receiver.setDuplex(layout)
                    return receiver
                }
                func poll(_ receiver: CoreReceiver) {
                    while let frame = receiver.pollFrame() {
                        guard frame.decoded else { continue }
                        if let id = frame.hqIdentity?.receptionID {
                            if seen.insert(id).inserted { direct += 1 }
                        } else {
                            direct += 1
                        }
                    }
                }
                while let samples = try? reader.next() {
                    for receiver in receivers { receiver.push(samples); poll(receiver) }
                }
                for receiver in receivers { receiver.finish(); poll(receiver) }
            }
            total += result.pictures
            audio += result.seconds
            details.append("\(result.name) \(result.pictures)/\(direct)")
            if result.pictures != direct || result.error != nil {
                problems.append("「\(result.name)」經過 app 解出 \(result.pictures) 張，直接解出 \(direct) 張\(result.error.map { "（\($0)）" } ?? "")")
            }
        }
        if results.count != urls.count { problems.append("給了 \(urls.count) 個錄音檔，結果只有 \(results.count) 個") }
        let summary = String(format: "%d 個錄音檔、共 %.0f 分鐘，經過 app 解出 %d 張（%.0f 秒解完）；每個檔案「經過 app／直接解」：", urls.count, audio / 60, total, appSeconds)
        report(name, problems.isEmpty, problems.isEmpty ? summary + details.joined(separator: "，") : problems.joined(separator: "；"))
    }

    /// 存著的輸出音量被別的程式或 defaults 指令改成範圍外的值、不是數字的值：讀進來要夾回 −40 到 0 dB，不是數字的用預設的 −6。
    /// 照單全收的話，正的值會讓送進電台的訊號削波，nan 會讓每一個取樣都是 nan。
    private static func testStoredLevel() {
        let name = "設定：存著的輸出音量不在範圍裡、不是數字"
        let suite = "nbtv-selftest-level-\(UUID().uuidString)"
        guard let store = UserDefaults(suiteName: suite) else { return report(name, false, "無法建立測試設定") }
        defer { store.removePersistentDomain(forName: suite) }
        var problems: [String] = []
        let cases: [(Any, Double)] = [(Double.nan, -6), (Double.infinity, -6), (-Double.infinity, -6), (1.0e300, 0), (-1.0e300, -40),
                                      (12.0, 0), (-90.0, -40), (-12.5, -12.5), (0.0, 0), (-40.0, -40), ("很大聲", -6)]
        for (stored, expected) in cases {
            store.set(stored, forKey: "outputLevelDb")
            let level = AppSettings(store: store).outputLevelDb
            if level != expected { problems.append("存著 \(stored)，讀進來是 \(level)，應該是 \(expected)") }
        }
        store.removeObject(forKey: "outputLevelDb")
        if AppSettings(store: store).outputLevelDb != -6 { problems.append("沒有存的時候不是 −6") }
        report(name, problems.isEmpty, problems.isEmpty ? "\(cases.count) 種值：範圍外的夾回 −40 到 0 dB，不是數字的用 −6" : problems.joined(separator: "；"))
    }

    private static func testSetupNetworkPTT() {
        let settings = AppSettings(store: nil)
        settings.pttMode = .rigctld
        settings.rigHost = "radio-a.local"
        settings.rigPort = "4532"
        settings.saveVerifiedNetwork(host: "radio-b.local", port: 4533, ptt: .keep)
        var ok = settings.networkPTTMatches(host: "RADIO-A.LOCAL", port: 4532) &&
            settings.setupNetworkHost == "radio-b.local" && settings.setupNetworkPort == "4533"
        settings.saveVerifiedNetwork(host: "radio-b.local", port: 4533, ptt: .disableMatching)
        ok = ok && settings.networkPTTMatches(host: "radio-a.local", port: 4532)
        settings.saveVerifiedNetwork(host: "radio-b.local", port: 4533, ptt: .enable)
        ok = ok && settings.networkPTTMatches(host: "radio-b.local", port: 4533)
        settings.saveVerifiedNetwork(host: "radio-b.local", port: 4533, ptt: .disableMatching)
        ok = ok && settings.pttMode == .none
        settings.pttMode = .cat
        settings.saveVerifiedNetwork(host: "::1", port: 4532, ptt: .keep)
        ok = ok && settings.pttMode == .cat && settings.rigHost == "::1"
        report("設定精靈的網路 PTT", ok, "保留原連線、啟用新位址、明確解除相同位址與保留序列 CAT")
    }

    private static func testIcomSetupPreferences() {
        let suite = "nbtv-selftest-icom-\(UUID().uuidString)"
        guard let store = UserDefaults(suiteName: suite) else { return report("Icom 網路設定", false, "無法建立測試設定") }
        defer { store.removePersistentDomain(forName: suite) }
        let settings = AppSettings(store: store)
        var ok = settings.preferredNetworkKind(for: 3085) == .icom && settings.preferredNetworkKind(for: 1036) == .rigctld
        settings.setupProfile = SetupRadioModel.ic705.rawValue
        settings.setupViaNetwork = true
        settings.pttMode = .rigctld
        settings.rigHost = "existing.local"
        settings.rigPort = "4533"
        settings.inputDeviceUID = "radio-input"
        ok = ok && settings.preferredNetworkKind(for: 3085) == .rigctld
        let link = SetupIcomLANLink(host: "192.0.2.42", port: 50001, modelID: 3085, frequency: 14_074_000, isUSBData: true)
        settings.setupNetworkKindModel = 3085
        settings.setupNetworkKind = .icom
        settings.saveVerifiedIcom(link, username: "station")
        let restored = AppSettings(store: store)
        ok = ok && restored.preferredNetworkKind(for: 3085) == .icom &&
            restored.setupIcomModel == link.modelID && restored.setupIcomHost == link.host &&
            restored.setupIcomPort == "50001" && restored.setupIcomUser == "station" &&
            restored.networkPTTMatches(host: "existing.local", port: 4533) && restored.inputDeviceUID == "radio-input"
        restored.setupNetworkKind = .rigctld
        ok = ok && restored.preferredNetworkKind(for: 3078) == .icom
        report("Icom 網路設定", ok, "保留既有 rigctld、分別記憶機型與直接連線位址，沿用原來的 PTT 與音效裝置")
    }

    private static func testSplitPreferences() {
        let name = "分頻單組的模式選擇與舊設定移轉"
        let suite = "nbtv-selftest-split-\(UUID().uuidString)"
        guard let store = UserDefaults(suiteName: suite) else { return report(name, false, "無法建立測試設定") }
        defer { store.removePersistentDomain(forName: suite) }
        store.set(1, forKey: "hfSplitGroups")
        store.set("overlay-v2", forKey: "voiceLayout")   // 拿掉的短波疊加：讀成短波分頻 V2
        let settings = AppSettings(store: store)
        var ok = settings.standardV2OnPause && settings.hfSplitSingleModes == [8] && settings.voiceLayout == .hfSplitV2 && VoiceLayout.stored("overlay") == .hfSplitV2
            && VoiceLayout.stored("沒有這種") == nil
        settings.standardV2OnPause = false
        settings.hfSplitSingleModes.insert(9)
        settings.hfSplitSingleModes.remove(8)
        settings.hqGroups = 6
        let restored = AppSettings(store: store)
        ok = ok && !restored.standardV2OnPause && restored.hfSplitSingleModes == [9] && restored.hqGroups == 6
        for (id, original) in [(8, 2), (9, 4), (10, 6)] {
            guard let mode = Modes.find(id) else { return report(name, false, "缺少模式 \(id)") }
            for layout: VoiceLayout? in [nil, .standard, .hfSplitV2] {
                let expected = layout == .hfSplitV2 ? 1 : original
                let modelName = layout == .hfSplitV2 ? LearnedModel.singleGroupNames[id] : mode.modelName
                ok = ok && mode.transmitGroups(hqGroups: restored.hqGroups, voice: layout, singleGroup: true) == expected
                    && mode.transmitGroups(hqGroups: restored.hqGroups, voice: layout, singleGroup: false) == original
                    && mode.transmitModelName(voice: layout, singleGroup: true) == modelName
            }
        }
        for id in 11...14 {
            guard let mode = Modes.find(id) else { return report(name, false, "缺少模式 \(id) 的模型") }
            for layout: VoiceLayout? in [nil, .standard, .hfSplitV2] {
                ok = ok && mode.transmitModelName(voice: layout, singleGroup: false) == mode.modelName
            }
        }
        report(name, ok, "模式 8 舊設定、8–10 組數選擇與 11–14 原版模型；舊設定的短波疊加換成短波分頻 V2")
    }

    /// 同一次 PTT 內送圖、暫停、再送圖，最後在暫停時停止。用實際送往模擬裝置的混音驗證兩次切換。
    private static func testPicturePause(_ image: Data, modeID: Int, standard onPause: Bool = true, nora: Bool = false) {
        let standard = onPause && !nora
        let layout: VoiceLayout = nora ? .hfSplitNoraV2 : .hfSplitV2
        let name = "模式 \(modeID) \(layout.title) 暫停與恢復影像" + (standard ? "（標準 RADE V2）" : "（維持分頻）")
        guard Voice.available else { return report(name, nil, "未編入語音") }
        setenv("NBTV_NO_DEVICES", "1", 1)
        let hq = Modes.find(modeID)?.progressive == true
        let settings = AppSettings(store: nil), ptt = RecordingPTT(), air = SampleCollector()
        guard settings.standardV2OnPause else { return report(name, false, "預設沒有切換到標準語音") }
        settings.standardV2OnPause = onPause
        settings.callsign = "N0CALL"
        settings.txModeID = modeID
        settings.hqGroups = 4
        settings.sourceKind = hq ? .video : .images
        settings.loopImages = true
        settings.loopVideo = true
        settings.voiceEnabled = true
        settings.voiceLayout = layout
        settings.voiceSource = .microphone
        settings.reporterEnabled = true  // 只驗證狀態，自測模式不能連網
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let rate = NBTV.sampleRate
        // 麥克風跟著模擬輸出的取樣數走，預墊半秒，避免 CI 計時器延遲被當成切換造成的斷音。
        let speech = speechLike(seconds: 20)
        // 模擬輸出會先於語音編碼器啟動。等錄音路徑就緒才送出第一批，
        // 否則慢速機器可能在編碼器開始收資料之前就丟掉整段預墊。
        let microphoneReady = DispatchSemaphore(value: 0)
        var spoken = 0
        model.debugUseSimulatedOutput { [weak model] block in
            air.append(block)
            if spoken == 0 && microphoneReady.wait(timeout: .now()) != .success { return }
            let end = min(speech.count, spoken + block.count + (spoken == 0 ? rate / 2 : 0))
            if end > spoken { model?.debugSpeak(Array(speech[spoken..<end])) }
            spoken = end
        }
        model.start()
        defer { model.shutdown() }
        let folder = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-pause-\(UUID())", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: folder) }
        let originals = [image, colorBars()]
        if hq {
            guard let url = Bundle.main.url(forResource: "voice-track", withExtension: "mp4") else {
                return report(name, false, "找不到測試影片")
            }
            model.openVideo(url, autoplay: false)
        } else {
            try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
            for (i, rgb) in originals.enumerated() {
                guard let cg = NBTV.image(fromRGB: rgb), Demo.writeImage(cg, to: folder.appendingPathComponent("\(i).png")) else {
                    return report(name, false, "無法建立測試圖片")
                }
            }
            guard model.openImages([folder]) == 2 else { return report(name, false, "無法開啟測試圖片") }
        }
        guard Demo.wait(timeout: 10, until: { model.canTransmit }), !model.canPausePicture else {
            return report(name, false, "來源未就緒，或待機時可暫停")
        }
        model.startTransmit()
        guard Demo.wait(timeout: 10, until: { model.voiceTxOn }) else {
            return report(name, false, "發射語音未就緒")
        }
        microphoneReady.signal()
        func pause(_ number: Int, stopWhileDraining: Bool = false) -> Bool {
            guard Demo.wait(timeout: 10, until: {
                model.txFrameNumber == number && model.txFrameProgress > 0.25 && model.voiceTxOn && model.canPausePicture
            }), !hq || model.videoPlaying else { return false }
            model.togglePicturePause()
            guard model.picturePausePending && !model.canPausePicture else { return false }
            if stopWhileDraining {
                Demo.spin(0.15)
                guard model.picturePausePending else { return false }
                model.stopTransmit()
                return model.txPhase == .stopping
            }
            return Demo.wait(timeout: 7) {
                model.picturePaused && !model.picturePausePending && model.txFramesSent == number
            }
        }
        guard pause(1) else { return report(name, false, "第一張未在預期邊界暫停，已送 \(model.txFramesSent) 張，\(model.notice ?? "")") }
        let first = air.take(), elapsed = model.txElapsed, position = model.videoPosition
        Demo.spin(1.7)
        let held = air.take()
        guard model.picturePaused, model.canPausePicture, !model.canSelectReceiveMode, settings.receiveMode == .automatic,
              model.txFramesSent == 1, model.txElapsed > elapsed + 1,
              model.voiceTxOn, model.reporterActivity(receiving: false) == (nora ? .off : .transmitting), ptt.take() == [true],
              !nora || (model.txVoiceLayout == layout && model.activeTransmitMode == .voice(.noraV2)
                        && !model.usesStandardPauseVoice && model.hamDVRoute(receiving: false) == nil),
              hq ? (!model.videoPlaying && abs(model.videoPosition - position) < 0.15) : model.imageIndex == 1 else {
            return report(name, false, "暫停時來源、計時、張數、語音或 PTT 異常")
        }
        model.togglePicturePause()
        if standard {
            guard model.switchingPauseVoice, !model.canPausePicture else { return report(name, false, "過早恢復影像") }
            model.togglePicturePause()  // 重複點擊不應取消正在進行的切換
            if modeID == 12 {
                // 等到恢復的當下即再按暫停。輪詢狀態的 20 ms 內，快速機器可能已開始送出下一張。
                let previousTrace = AppModel.trace
                defer { AppModel.trace = previousTrace }
                var pausedAgain = false
                AppModel.trace = { event in
                    guard event == "恢復影像：開始準備下一張", !pausedAgain else { return }
                    pausedAgain = true
                    model.togglePicturePause()
                }
                guard Demo.wait(timeout: 4, until: { pausedAgain && model.picturePaused }), model.txFramesSent == 1 else {
                    return report(name, false, "快速再次暫停失敗，已送 \(model.txFramesSent) 張")
                }
                model.togglePicturePause()
            }
            guard Demo.wait(timeout: 3, until: { model.canPausePicture }), !model.picturePaused else {
                return report(name, false, "未恢復分頻語音")
            }
        }
        let stopEarly = modeID == 9 || modeID == 11
        guard pause(2, stopWhileDraining: stopEarly) else { return report(name, false, "未續送第二張或無法再次暫停，已送 \(model.txFramesSent) 張，\(model.notice ?? "")") }
        if !stopEarly { model.stopTransmit() }
        guard Demo.wait(timeout: 8, until: { model.txPhase == .idle }) else { return report(name, false, "暫停中停止未收尾") }
        Demo.spin(0.3)
        guard ptt.take() == [false], !model.picturePaused, !model.picturePausePending, !model.canPausePicture, model.notice == nil else {
            return report(name, false, "停止後 PTT 或暫停狀態有誤，\(model.notice ?? "")")
        }
        let captured = first + held + air.take() + Demo.silence(seconds: 1)
        let picture = CoreReceiver()
        picture.setDuplex(layout)
        let frames = Demo.receive(captured, receiver: picture).flatMap(\.frames).filter { $0.decoded && $0.headerOK && $0.modeID == modeID }
        guard frames.count == 2, frames[0].sequence != frames[1].sequence else {
            return report(name, false, "應有兩張不同圖號，實收 \(frames.map(\.sequence))")
        }
        if hq {
            let expected = modeID == 8 ? 2 : 4
            guard frames.allSatisfy({ $0.hqGroups == expected && $0.hqReceived == 1 }) else {
                return report(name, false, "多組模式未在第一組後暫停")
            }
        } else {
            for (i, frame) in frames.enumerated() {
                guard let rgb = frame.rgb, difference(rgb, originals[i]) < difference(rgb, originals[1 - i]) else {
                    return report(name, false, "恢復時已預排的圖片重複或跳過")
                }
            }
        }
        // 相容設定在暫停時保持分頻；標準設定應能由未啟用自動跟隨的純語音 V2 接收。
        var high = 0.0, total = 0.0
        for row in Demo.monitorRows(held) {
            for (bin, db) in row.enumerated() {
                let power = pow(10.0, Double(db) / 10)
                total += power
                if Double(bin) * NBTV.spectrumMaxHz / Double(NBTV.spectrumBins - 1) >= 1335 { high += power }
            }
        }
        guard let rx = (standard || nora) ? VoiceReceiver(mode: .image) : VoiceReceiver(layout: layout),
              let pure = VoiceReceiver(layout: .voiceOnlyV2)
            else { return report(name, false, "無法建立接收器") }
        var heard = [Float](), pureHeard = [Float](), resumed = [Float]()
        var reportedStandard = false
        for start in stride(from: 0, to: captured.count, by: rate / 50) {
            let block = Array(captured[start..<min(start + rate / 50, captured.count)])
            let pcm = rx.process(block)
            let standardSpeech = pure.process(block)
            if standard {
                if (first.count ..< first.count + held.count).contains(start) {
                    if rx.standard { heard += pcm }
                    if case let .radeV2(snr)? = rx.monitoredVoice, snr.isFinite { reportedStandard = true }
                    pureHeard += standardSpeech
                } else if start >= first.count + held.count, !rx.standard, rx.status.oversEnded >= 2 {
                    resumed += pcm
                }
            } else if (first.count - rate / 5 ..< first.count + held.count + rate / 2).contains(start) {
                guard rx.status.synced, rx.status.oversEnded == 0 else { return report(name, false, "切換期間語音失鎖或提前結束") }
                heard += pcm
            }
        }
        // 再交給 App 的自動接收流程，確認不用切到純語音也能繼續出聲，恢復後的圖片會進入「最近收到」。
        let speaker = SampleCollector()
        model.debugStartReceiving { speaker.append($0) }
        let step = rate / 5
        for start in stride(from: 0, to: captured.count, by: step) {
            model.debugReceive(Array(captured[start..<min(start + step, captured.count)]))
            Demo.spin(0.015)
        }
        model.debugReceive(Demo.silence(seconds: 4))
        Demo.spin(0.3)
        guard model.history.count == 2, model.history.allSatisfy({ $0.modeID == modeID && $0.callsign == settings.callsign }) else {
            let detail = model.history.map { "M\($0.modeID) #\($0.sequence) \($0.callsign) ×\($0.airtimeFactor)" }
            return report(name, false, "App 自動接收預期 2 張，收到 \(detail.count) 張 \(detail)")
        }
        if nora && !model.history.allSatisfy({ $0.noraV2SnrDb != nil && $0.radeV2SnrDb == nil && $0.videoSNRStamp.contains("NORA V2") }) {
            return report(name, false, "分頻 NORA V2 影像的語音 SNR 或匯出標示錯誤")
        }
        guard Demo.power(speaker.take()) > 1e-7 else {
            return report(name, false, "App 自動接收時喇叭沒有聲音")
        }
        let ok: Bool
        if standard {
            ok = reportedStandard && heard.count > rate / 2 && pureHeard.count > rate / 2 && resumed.count > rate / 4 &&
                Demo.power(heard) > 1e-7 && Demo.power(pureHeard) > 1e-7 && Demo.power(resumed) > 1e-7 &&
                rx.status.oversEnded >= 3 && pure.status.oversEnded >= 1 && model.debugVoiceGaps == 0
        } else {
            ok = high < total * 0.01 && heard.count >= held.count && Demo.power(heard) > 1e-7
                && model.debugVoiceGaps == 0 && rx.status.oversEnded == 1
        }
        if !ok {
            return report(name, false, "跟隨 \(heard.count)、純語音 \(pureHeard.count)、恢復分頻 \(resumed.count) 取樣，結束標記 \(rx.status.oversEnded)/\(pure.status.oversEnded)，缺料 \(model.debugVoiceGaps) 次")
        }
        let voiceDetail = standard
            ? String(format: "純語音接收 %.2f 秒、自動跟隨 %.2f 秒", Double(pureHeard.count) / Double(rate), Double(heard.count) / Double(rate))
            : String(format: "影像頻段佔 %.3f%%", high / max(total, 1e-12) * 100)
        report(name, true, String(format: "App 自動收回兩張，暫停 %.2f 秒，%@，語音缺料 %d 次，結束標記 %d 次，PTT 按下及放開各一次",
                                  Double(held.count) / Double(rate), voiceDetail, model.debugVoiceGaps, rx.status.oversEnded))

        // 再次發射後，讓模擬麥克風在暫停影像時斷線。佇列排空後必須自動放開 PTT。
        guard modeID == 14, standard else { return }
        let safety = "暫停影像時麥克風失去輸入"
        model.debugUseSimulatedOutput(sink: nil)
        model.startTransmit()
        guard Demo.wait(timeout: 5, until: { model.voiceTxOn }) else { return report(safety, false, "重新發射失敗") }
        model.debugSpeak(Array(speech.prefix(rate * 7 / 4)))
        guard pause(1) else { return report(safety, false, "無法暫停影像") }
        let limit = AppModel.deadAirSeconds
        defer { AppModel.deadAirSeconds = limit }
        AppModel.deadAirSeconds = 0.6
        let stopped = Demo.wait(timeout: 5) { model.txPhase == .idle }
        Demo.spin(0.3)
        report(safety, stopped && !model.picturePaused && model.notice == L("語音來源中斷，已停止發射並放開 PTT")
               && ptt.take() == [true, false], model.notice ?? "沒有中斷提示")
    }

    /// 不操作 PTT，不開裝置；連續換三種語音，在同一個接收機上分別驗即時通報與錄音。
    private static func testAutomaticVoice() {
        let name = "預設自動接收與發射預選獨立"
        guard Voice.available else { return report(name, nil, "未編入語音") }
        let suite = "nbtv-selftest-voice-auto-\(UUID())"
        guard let store = UserDefaults(suiteName: suite) else { return report(name, false, "無法建立測試設定") }
        defer { store.removePersistentDomain(forName: suite) }
        store.set(true, forKey: "voiceOnly")
        store.set(VoiceLayout.voiceOnlyV1.rawValue, forKey: "voiceOnlyLayout")
        let settings = AppSettings(store: store)
        let model = AppModel(settings: settings, live: true)
        defer { model.shutdown() }
        guard settings.receiveMode == .automatic, model.receivedPureVoice == nil,
              model.activeTransmitMode == .voiceV1 else { return report(name, false, "舊發射設定覆蓋接收預設值") }

        let engine = RadioEngine()
        defer { engine.stopReceiving() }
        var observed: [VoiceLayout] = []
        var tuningOnV1 = false
        engine.onRxUpdate = { update in
            guard update.voiceSynced == true, let monitored = update.monitoredVoice else { return }
            let layout = monitored.pureLayout ?? .hfSplitV2
            if observed.last != layout { observed.append(layout) }
            if layout == .voiceOnlyV1 && update.voiceTuning != nil { tuningOnV1 = true }
            model.apply(update)
        }
        do { try engine.startReceiving(deviceID: nil) }
        catch { return report(name, false, error.localizedDescription) }
        let segments: [VoiceLayout] = [.voiceOnlyV2, .voiceOnlyV1, .hfSplitV2, .voiceOnlyV2]
        let speech = speechLike(seconds: 3)
        var recording = [Float]()
        for (index, layout) in segments.enumerated() {
            guard let sender = VoiceSender(layout: layout, modeID: 14) else { return report(name, false, "語音編碼器失敗") }
            let signal = sender.process(speech, source: .microphone)
            let tail = sender.finish() + Demo.silence(seconds: 0.4)
            recording += signal + tail
            // 每段分兩批，第一批也可能仍未同步。讓更新越過 80 ms 的畫面節流。
            let midpoint = signal.count / 2
            engine.debugReceive(Array(signal.prefix(midpoint)))
            Demo.spin(0.1)
            engine.debugReceive(Array(signal.dropFirst(midpoint)))
            guard Demo.wait(timeout: 2, until: { observed.count == index + 1 && observed.last == layout }),
                  model.voiceRxSynced, model.receivedPureVoice == (layout.voiceOnly ? layout : nil),
                  model.activeTransmitMode == .voiceV1, model.txPhase == .idle else {
                return report(name, false, "第 \(index + 1) 段 \(layout.title) 失敗，實際 \(observed)")
            }
            engine.debugReceive(tail)
        }
        guard !tuningOnV1, observed == segments else { return report(name, false, "V1 誤顯示頻偏或選路錯誤") }
        engine.onRxUpdate = nil
        let clip = engine.beginRecording(epoch: Date())
        _ = engine.pushRecording(recording, generation: clip.generation)
        engine.finishRecording(generation: clip.generation)
        let seconds = Double(clip.voice?.spokenSamples ?? 0) / 16000
        guard seconds > 9 else { return report(name, false, "自動接收錄音只有 \(seconds) 秒語音") }
        for mode in ReceiveMode.allCases {
            model.selectReceiveMode(mode)
            let saved = AppSettings(store: store)
            guard saved.receiveMode == mode, saved.voiceOnly, saved.voiceOnlyLayout == .voiceOnlyV1,
                  model.activeTransmitMode == .voiceV1, model.txPhase == .idle else {
                return report(name, false, "接收選擇未保存或改變發射設定")
            }
        }
        model.selectReceiveMode(.voiceV2)
        model.selectTransmitMode(.picture)
        report(name, settings.receiveMode == .voiceV2 && model.receivedPureVoice == .voiceOnlyV2 && model.activeTransmitMode == .picture,
               String(format: "V2 → V1 → 分頻 V2 → V2，語音 %.2f 秒，所有接收偏好獨立保存", seconds))
    }

    /// 僅使用合成語音及記憶體裡的訊號，驗證手動、連續自動辨識與錄音解碼。
    private static func testNoraVoice() {
        let name = "NORA 與 Mondrian 純語音"
        guard Voice.available else { return report(name, nil, "未編入語音") }
        let suite = "nbtv-selftest-nora-\(UUID())"
        guard let store = UserDefaults(suiteName: suite), let auto = VoiceReceiver(mode: .automatic) else {
            return report(name, false, "無法建立測試設定或接收機")
        }
        defer { store.removePersistentDomain(forName: suite) }
        let settings = AppSettings(store: store)
        let model = AppModel(settings: settings, live: true)
        defer { model.shutdown() }
        let speech = speechLike(seconds: 4)
        let engine = RadioEngine()
        for mode in [ReceiveMode.noraV1, .noraV2, .mondrian] {
            guard let layout = mode.fixedVoice, let sender = VoiceSender(layout: layout, modeID: 99),
                  let fixed = VoiceReceiver(mode: mode) else { return report(name, false, "\(mode.title) 編解碼器失敗") }
            model.selectTransmitMode(.voice(layout))
            model.selectReceiveMode(.voiceV1)
            let saved = AppSettings(store: store)
            guard saved.voiceOnly, saved.voiceOnlyLayout == layout, saved.receiveMode == .voiceV1,
                  model.activeTransmitMode == .voice(layout), model.reporterMode == nil,
                  layout.voiceLowHz < layout.voiceHighHz, layout.gapSamples > 0,
                  Int((layout.startSeconds * Double(NBTV.sampleRate)).rounded()) == 2 * layout.gapSamples else {
                return report(name, false, "\(mode.title) 發射設定、頻帶或通報模式不符")
            }
            let signal = sender.process(speech, source: .microphone) + sender.finish() + Demo.silence(seconds: 1)
            var manual = 0, detected = 0
            var heardMode = false, wrongMode = false, audible = false
            let ends = auto.status.oversEnded
            for start in stride(from: 0, to: signal.count, by: 960) {
                let block = Array(signal[start..<min(start + 960, signal.count)])
                let a = fixed.process(block), b = auto.process(block)
                // NORA V2 的最後一幀與結束標記一起送出，這時通報已解除。
                manual += a.count
                detected += b.count
                if let report = auto.monitoredVoice {
                    if report.pureLayout == layout { heardMode = true } else { wrongMode = true }
                }
                if b.contains(where: { abs($0) > 0.001 }) { audible = true }
            }
            engine.setReceiveMode(mode)
            let clip = engine.beginRecording(epoch: Date())
            _ = engine.pushRecording(signal, generation: clip.generation)
            engine.finishRecording(generation: clip.generation)
            let recorded = clip.voice?.spokenSamples ?? 0
            var update = RxUpdate(voiceSynced: true, voiceSnrDb: 5)
            update.monitoredVoice = .hamDVOnly(layout, 5)
            let ok = manual > 3 * NBTV.sampleRate && detected == manual && recorded > 3 * 16000 &&
                heardMode && !wrongMode && audible && auto.status.oversEnded == ends + 1 && fixed.status.oversEnded == 1 &&
                AppModel.reporterSpots(update, pure: layout).isEmpty && AppModel.reporterSpots(update, pure: nil).isEmpty
            report(mode.title, ok, "手動 \(manual)、自動 \(detected) 取樣（48 kHz），錄音 \(recorded) 取樣（16 kHz）")
        }
    }

    private static func testNoraSplit(_ image: Data) {
        let name = "影像搭配 NORA V2"
        guard Voice.available else { return report(name, nil, "未編入語音") }
        let suite = "nbtv-selftest-nora-split-\(UUID())"
        guard let store = UserDefaults(suiteName: suite), let hq = Modes.find(8), let fm = Modes.find(3) else {
            return report(name, false, "無法建立測試設定")
        }
        defer { store.removePersistentDomain(forName: suite) }
        let settings = AppSettings(store: store)
        let model = AppModel(settings: settings, live: false)
        defer { model.shutdown() }
        settings.txModeID = hq.id
        model.setPictureVoiceEnabled(true)
        guard model.requestedTransmitVoiceLayout == .hfSplitV2 else { return report(name, false, "預設應使用 RADE V2") }
        model.setPictureVoiceLayout(.hfSplitNoraV2)
        let layout = model.requestedTransmitVoiceLayout
        guard layout == .hfSplitNoraV2, layout?.codec == Int32(NBTV_VOICE_NORA_V2), layout?.gapSamples == 5760,
              layout?.pauseMode == Int32(NBTV_PAUSE_MODE_SPLIT_NORA_V2), model.reporterMode == nil,
              model.hamDVRoute(receiving: false) == nil,
              hq.transmitGroups(hqGroups: 6, voice: layout, singleGroup: true) == 1,
              hq.transmitModelName(voice: layout, singleGroup: true) == hq.transmitModelName(voice: .hfSplitV2, singleGroup: true),
              hq.secondsText(groups: 6, voice: layout, singleGroup: true) == hq.secondsText(groups: 6, voice: .hfSplitV2, singleGroup: true) else {
            return report(name, false, "短波語音、通報、單組模型或時間錯誤")
        }
        settings.txModeID = fm.id
        let speech = speechLike(seconds: 4)
        for split in [VoiceLayout.standardNoraV2, .narrowNoraV2] {
            model.setPictureVoiceLayout(split)
            let tx = CoreTransmitter()
            guard model.requestedTransmitVoiceLayout == split, split.codec == NBTV_VOICE_NORA_V2,
                  split.slowFactor == (split.fmNarrow ? 1.8 : 1.5), split.hamDVMode == nil, split.reporterMode == nil,
                  tx.setDuplex(split, modeID: fm.id), tx.setMode(fm.id),
                  let sender = VoiceSender(layout: split, modeID: fm.id), let rgb = Demo.enlarge(image, to: fm.pictureSize) else {
                return report(name, false, "無法啟動 FM \(split.title)")
            }
            tx.setCallsign("N0CALL")
            var signal = sender.process(speech, source: split.fmNarrow ? .microphone : .video) + sender.finish()
            var picture = Demo.silence(seconds: 1)
            for _ in 0..<2 {
                guard let frame = tx.encode(rgb: rgb) else { return report(name, false, "FM 圖片編碼失敗") }
                picture += frame.samples
            }
            picture += tx.finish()
            guard signal.count >= picture.count else { return report(name, false, "測試語音太短") }
            for i in picture.indices { signal[i] += picture[i] }
            signal += Demo.silence(seconds: 1)
            let engine = RadioEngine()
            var frames: [DecodedFrame] = []
            engine.onRxUpdate = { frames += $0.frames }
            let clip = engine.beginRecording(epoch: Date())
            _ = engine.pushRecording(signal, generation: clip.generation)
            engine.finishRecording(generation: clip.generation)
            guard Demo.wait(timeout: 2, until: { frames.count >= 2 }),
                  frames.count == 2, frames.allSatisfy({ $0.modeID == fm.id && $0.decoded && $0.callsign == "N0CALL"
                      && $0.noraV2SnrDb != nil && $0.radeV2SnrDb == nil && $0.airtimeFactor == split.slowFactor }),
                  (clip.voice?.spokenSamples ?? 0) > 3 * 16_000,
                  AppModel.reporterSpots(RxUpdate(frames: frames), pure: nil).isEmpty else {
                return report(name, false, "\(split.title) 自動接收 \(frames.count) 張，錄音 \(clip.voice?.spokenSamples ?? 0) 取樣")
            }
        }
        settings.txModeID = hq.id
        model.setPictureVoiceLayout(.hfSplitV2)
        model.setPictureVoiceLayout(.hfSplitNoraV2)
        model.selectPureVoice(.voiceOnlyV1)
        model.selectTransmitMode(.picture)
        let saved = AppSettings(store: store)
        let ok = saved.voiceLayout == .hfSplitNoraV2 && saved.voiceOnlyLayout == .voiceOnlyV1 && saved.fmNarrow
            && model.compatiblePictureVoiceLayout(for: fm) == .narrowNoraV2 && saved.receiveMode == .automatic
        report(name, ok, "短波單組與偏好保存，FM 標準及窄版面各收回兩張與語音")
    }

    private static func testVoiceToggle() {
        let name = "影像與純語音快切"
        guard Voice.available else { return report(name, nil, "未編入語音") }
        let suite = "nbtv-selftest-voice-toggle-\(UUID())"
        guard let store = UserDefaults(suiteName: suite) else { return report(name, false, "無法建立測試設定") }
        defer { store.removePersistentDomain(forName: suite) }
        for enabled in [false, true] {
            store.set("voice-only-v1", forKey: "voiceLayout")
            store.set(enabled, forKey: "voiceEnabled")
            let legacy = AppSettings(store: store)
            guard legacy.voiceOnly == enabled, legacy.voiceOnlyLayout == .voiceOnlyV1, !legacy.voiceEnabled, !legacy.voiceLayout.voiceOnly else {
                return report(name, false, "舊版純語音 V1 設定移轉錯誤")
            }
            store.removePersistentDomain(forName: suite)
        }
        guard let url = Bundle.main.url(forResource: "voice-track", withExtension: "mp4") else { return report(name, false, "找不到測試影片") }
        setenv("NBTV_NO_DEVICES", "1", 1)
        let settings = AppSettings(store: store), ptt = RecordingPTT()
        settings.callsign = "N0CALL"
        settings.debugPTTDriver = { ptt }
        settings.txModeID = 10
        settings.hqGroups = 6
        settings.hfSplitSingleModes = [9, 10]
        settings.sourceKind = .video
        settings.voiceSource = .video
        settings.loopVideo = true
        let model = AppModel(settings: settings, live: true)
        model.debugUseSimulatedOutput(sink: nil)
        model.start()
        defer { model.shutdown() }
        model.openVideo(url)
        guard Demo.wait(timeout: 8, until: { model.videoPlaying && model.videoPosition > 0.3 }) else {
            return report(name, false, "測試影片無法播放")
        }
        guard !model.pureVoiceSelected, settings.voiceOnlyLayout == .voiceOnlyV2 else { return report(name, false, "初始模式有誤") }
        model.setPictureVoiceEnabled(true)
        model.selectPureVoice(.voiceOnlyV1)
        let paused = model.videoPosition
        guard model.pureVoiceSelected, model.requestedTransmitVoiceLayout == .voiceOnlyV1, !model.videoPlaying, model.canTransmit else {
            return report(name, false, "一鍵切換到純語音 V1 失敗或未暫停影片")
        }
        model.selectPureVoice(.voiceOnlyV2)
        guard model.pureVoiceSelected, model.requestedTransmitVoiceLayout == .voiceOnlyV2 else { return report(name, false, "純語音時一鍵切換 V2 未生效") }
        model.selectPureVoice(.voiceOnlyV1)
        let saved = AppSettings(store: store)
        guard saved.voiceOnly, saved.voiceOnlyLayout == .voiceOnlyV1, saved.voiceEnabled, saved.voiceLayout == .hfSplitV2 else {
            return report(name, false, "重新載入後沒有保留兩組設定")
        }
        Demo.spin(0.3)
        model.setVoiceOnly(false)
        Demo.spin(0.3)
        let restored = AppSettings(store: store)
        let ok = !restored.voiceOnly && restored.voiceOnlyLayout == .voiceOnlyV1 && model.requestedTransmitVoiceLayout == .hfSplitV2
            && settings.txModeID == 10 && settings.hqGroups == 6 && settings.hfSplitSingleModes == [9, 10]
            && settings.sourceKind == .video && settings.voiceSource == .video && !model.videoPlaying && abs(model.videoPosition - paused) < 0.15
            && model.txPhase == .idle && !model.voiceTxOn && ptt.take().isEmpty

        var problems: [String] = []
        if !ok { problems.append("切換前待機狀態或影片暫停位置不符") }

        // 發射中不斷開 PTT 熱切換：從純語音 V2 起叫 → 熱切影像（分頻 V2）→ 熱切純語音 V1 → 熱切純語音 V2 → 停止
        settings.txModeID = 14
        settings.voiceSource = .microphone
        settings.voiceEnabled = true
        model.selectPureVoice(.voiceOnlyV2)
        let speech = speechLike(seconds: 30)
        var spoken = 0
        let began = ProcessInfo.processInfo.systemUptime
        func talkUntil(_ timeout: Double, _ done: () -> Bool) -> Bool {
            Demo.wait(timeout: timeout) {
                let due = min(speech.count, Int((ProcessInfo.processInfo.systemUptime - began + 0.6) * Double(NBTV.sampleRate)))
                if due > spoken {
                    model.debugSpeak(Array(speech[spoken..<due]))
                    spoken = due
                }
                return done()
            }
        }
        model.startTransmit()
        if !talkUntil(8, { model.txPhase == .transmitting && model.activeTransmitMode == .voiceV2 && model.canHotSwitch }) {
            problems.append("純語音 V2 起叫逾時")
        }
        model.selectReceiveMode(.voiceV1)
        if model.canSelectReceiveMode || settings.receiveMode != .automatic {
            problems.append("發射中接收選單沒有鎖定")
        }
        let pttStart1 = ptt.take()
        if pttStart1 != [true] { problems.append("起叫 PTT 應為 [true]，實際 \(pttStart1)") }
        model.selectTransmitMode(.picture)
        if !talkUntil(12, { model.activeTransmitMode == .picture && model.txFramesSent >= 1 && model.canHotSwitch }) {
            problems.append("熱切影像送圖逾時（mode=\(model.activeTransmitMode), frames=\(model.txFramesSent), canHotSwitch=\(model.canHotSwitch)）")
        }
        let pttPic = ptt.take()
        if !pttPic.isEmpty { problems.append("熱切影像時 PTT 異動 \(pttPic)") }
        model.selectTransmitMode(.voiceV1)
        if !talkUntil(10, { model.activeTransmitMode == .voiceV1 && model.txVoiceLayout == .voiceOnlyV1 && model.canHotSwitch }) {
            problems.append("熱切純語音 V1 逾時")
        }
        let pttV1 = ptt.take()
        if !pttV1.isEmpty { problems.append("熱切純語音 V1 時 PTT 異動 \(pttV1)") }
        for layout in [VoiceLayout.noraV1, .noraV2, .mondrian] {
            model.selectTransmitMode(.voice(layout))
            if !talkUntil(6, { model.activeTransmitMode == .voice(layout) && model.txVoiceLayout == layout && model.canHotSwitch }) {
                problems.append("熱切 \(layout.title) 逾時")
            }
            if !ptt.take().isEmpty { problems.append("熱切 \(layout.title) 時 PTT 異動") }
        }
        model.selectTransmitMode(.voiceV2)
        if !talkUntil(10, { model.activeTransmitMode == .voiceV2 && model.txVoiceLayout == .voiceOnlyV2 && model.canHotSwitch }) {
            problems.append("熱切純語音 V2 逾時")
        }
        let pttV2 = ptt.take()
        if !pttV2.isEmpty { problems.append("熱切純語音 V2 時 PTT 異動 \(pttV2)") }
        model.stopTransmit()
        if !talkUntil(10, { model.txPhase == .idle && !model.hasPendingPTTReleases }) {
            problems.append("第一段停止或放開 PTT 逾時")
        }
        if !model.canSelectReceiveMode || settings.receiveMode != .automatic {
            problems.append("停止發射後接收選擇失效")
        }
        let pttEnd1 = ptt.take()
        if pttEnd1 != [false] || !model.pureVoiceSelected || settings.voiceOnlyLayout != .voiceOnlyV2 {
            problems.append("第一段結束狀態不符（ptt=\(pttEnd1), pureVoice=\(model.pureVoiceSelected), layout=\(settings.voiceOnlyLayout)）")
        }

        // 發射中熱切換「影像疊加語音」：純影像（無語音）→ 勾選疊加語音 → 取消疊加語音 → 停止，全程不斷 PTT
        if model.txPhase == .idle {
            model.setVoiceOnly(false)
            model.setPictureVoiceEnabled(false)
            let speech2 = speechLike(seconds: 35)
            var spoken2 = 0
            let began2 = ProcessInfo.processInfo.systemUptime
            func talkUntil2(_ timeout: Double, _ done: () -> Bool) -> Bool {
                Demo.wait(timeout: timeout) {
                    let due = min(speech2.count, Int((ProcessInfo.processInfo.systemUptime - began2 + 0.6) * Double(NBTV.sampleRate)))
                    if due > spoken2 {
                        model.debugSpeak(Array(speech2[spoken2..<due]))
                        spoken2 = due
                    }
                    return done()
                }
            }
            model.startTransmit()
            if !talkUntil2(10, { model.txPhase == .transmitting && model.txFramesSent >= 1 && !model.voiceTxOn && model.canEditPictureOverlay }) {
                problems.append("純影像啟動逾時")
            }
            let pttStart2 = ptt.take()
            if pttStart2 != [true] { problems.append("純影像啟動 PTT 應為 [true]，實際 \(pttStart2)") }
            model.setPictureVoiceEnabled(true)
            if !talkUntil2(12, { model.voiceTxOn && model.txVoiceLayout == .hfSplitV2 && model.txFramesSent >= 2 && model.canEditPictureOverlay }) {
                problems.append("發射中開啟疊加語音逾時（voiceTxOn=\(model.voiceTxOn), layout=\(String(describing: model.txVoiceLayout)), frames=\(model.txFramesSent)）")
            }
            let pttOn = ptt.take()
            if !pttOn.isEmpty { problems.append("開啟疊加語音時 PTT 異動 \(pttOn)") }
            model.setPictureVoiceEnabled(false)
            if !talkUntil2(12, { !model.voiceTxOn && model.txVoiceLayout == nil && model.txFramesSent >= 3 && model.canEditPictureOverlay }) {
                problems.append("發射中取消疊加語音逾時（voiceTxOn=\(model.voiceTxOn), layout=\(String(describing: model.txVoiceLayout)), frames=\(model.txFramesSent)）")
            }
            let pttOff = ptt.take()
            if !pttOff.isEmpty { problems.append("取消疊加語音時 PTT 異動 \(pttOff)") }
            model.stopTransmit()
            if !talkUntil2(10, { model.txPhase == .idle && !model.hasPendingPTTReleases }) {
                problems.append("第二段停止或放開 PTT 逾時")
            }
            let pttEnd2 = ptt.take()
            if pttEnd2 != [false] || settings.voiceEnabled {
                problems.append("第二段結束狀態不符（ptt=\(pttEnd2), voiceEnabled=\(settings.voiceEnabled)）")
            }
        }
        report(name, problems.isEmpty, problems.isEmpty
               ? "頂部三段一鍵快切、發射中全模式熱切換（V2→影像→V1→V2 與影像疊加語音開關熱切不斷 PTT）、舊設定移轉與影片暫停位置"
               : problems.joined(separator: "；"))
    }

    private static func testVoiceSpeaker() {
        let name = "喇叭裝置變更與電台回送保護"
        let speaker = AudioDevice(id: 1, uid: "a", name: "Speaker", inputChannels: 0, outputChannels: 2)
        let radio = AudioDevice(id: 2, uid: "b", name: "Radio", inputChannels: 0, outputChannels: 2)
        let settings = AppSettings(store: nil)
        settings.voiceEnabled = false
        let model = AppModel(settings: settings, live: false)
        var calls = [UInt32?]()
        func update(_ device: AudioDevice?, _ output: AudioDevice, rate: Double = 48000, busy: Bool = false) -> String? {
            model.updateSpeaker(speaker: device, output: output, rate: rate) { id in
                calls.append(id)
                if busy { throw AudioIOError(message: "busy") }
            }
            return model.speakerWarning
        }
        guard update(speaker, radio) == nil, update(speaker, radio) == nil, calls == [1],
              update(speaker, speaker) != nil, calls == [1, nil], model.visibleSpeakerWarning == nil else {
            return report(name, false, "裝置未變卻重開喇叭，或未阻止語音回送")
        }
        model.apply(RxUpdate(voiceSynced: true))
        model.apply(RxUpdate())
        guard model.visibleSpeakerWarning != nil, update(speaker, radio) == nil, model.visibleSpeakerWarning == nil,
              update(speaker, radio, rate: 44100) == nil,
              update(nil, radio) != nil, calls == [1, nil, 1, 1, nil],
              update(speaker, radio, busy: true)?.contains("Speaker") == true,
              update(speaker, radio) == nil, update(radio, speaker) == nil,
              calls == [1, nil, 1, 1, nil, 1, 1, 2] else {
            return report(name, false, "開關順序錯誤或警告未解除，\(calls)")
        }
        report(name, true, "同裝置停播，分開後恢復，裝置消失、忙碌、取樣率改變皆可重開")
    }

    private static func testVoiceTuning() {
        let name = "語音頻偏與自動校正提示"
        guard Voice.available else { return report(name, nil, "未編入語音") }
        let settings = AppSettings(store: nil)
        let model = AppModel(settings: settings, live: true)
        let high = VoiceTuning(nbtv_voice_tuning(offset_hz: 0, corrected: 0, mistune: 1), synced: false)
        let low = VoiceTuning(nbtv_voice_tuning(offset_hz: 0, corrected: 0, mistune: -1), synced: false)
        guard high == .searching(high: true), low == .searching(high: false),
              high?.offsetText == nil, high?.detail != low?.detail,
              VoiceTuning(nbtv_voice_tuning(), synced: false) == nil else {
            return report(name, false, "未同步時方向或空白狀態錯誤")
        }
        let speech = speechLike(seconds: 6)
        for (layout, shift) in [(VoiceLayout.voiceOnlyV2, 60), (.narrow, -60), (.voiceOnlyV2, 15), (.voiceOnlyV1, 0)] {
            guard let tx = VoiceSender(layout: layout, modeID: 10) else { return report(name, false, layout.title) }
            let signal = tx.process(speech, source: .microphone)
            let samples = Demo.radioChannel(signal, signalPower: Demo.power(signal), snrDb: nil, shiftHz: Double(shift))
            let engine = RadioEngine()
            engine.setReceiveMode(layout == .voiceOnlyV1 ? .voiceV1 : layout == .voiceOnlyV2 ? .voiceV2 : .image)
            var update: RxUpdate?
            engine.onRxUpdate = { update = $0 }
            do { try engine.startReceiving(deviceID: nil) }
            catch { return report(name, false, error.localizedDescription) }
            engine.debugReceive(samples)
            engine.stopReceiving()
            guard Demo.wait(timeout: 2, until: { update != nil }), var update, update.voiceSynced == true else {
                return report(name, false, "\(layout.title) \(shift) Hz 未同步")
            }
            update.inputTime = .now()  // 這次一次送進六秒的測試資料，模擬剛收到最後一段
            model.apply(update)
            if layout == .voiceOnlyV1 {
                guard model.voiceRxTuning == nil else { return report(name, false, "V1 誤顯示頻偏") }
                continue
            }
            guard case let .locked(hz, corrected) = model.voiceRxTuning, abs(hz - shift) <= 2,
                  corrected == (abs(shift) == 60), model.voiceRxTuning?.offsetText?.hasPrefix(shift > 0 ? "+" : "−") == true else {
                return report(name, false, "\(layout.title) \(shift) Hz 顯示 \(model.voiceRxTuning?.detail ?? "—")")
            }
        }
        model.apply(RxUpdate(voiceSynced: false, voiceTuning: low))
        guard model.voiceRxTuning == low else { return report(name, false, "未同步時無方向提示") }
        settings.voiceOnly.toggle()
        guard model.voiceRxTuning == low else { return report(name, false, "切換發射時清掉接收提示") }
        settings.receiveMode = .voiceV1
        guard model.voiceRxTuning == nil else { return report(name, false, "切換接收後殘留提示") }
        model.apply(RxUpdate(voiceSynced: true, voiceTuning: .locked(hz: 60, corrected: true), inputTime: .now() - .seconds(3)))
        guard model.voiceRxTuning == nil, !model.voiceRxSynced else { return report(name, false, "誤顯示過時的校正結果") }
        model.apply(RxUpdate(voiceSynced: false, voiceTuning: high, recording: true))
        report(name, model.voiceRxTuning == nil, "純語音 +60/+15 Hz、分頻 −60 Hz，V1 和錄音不顯示")
    }

    private static func testVoiceOnly(_ picture: Data) {
        guard Voice.available else { return report("純語音 V1/V2", true, "未編入語音") }
        setenv("NBTV_NO_DEVICES", "1", 1)
        let pictureFile = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-picture-\(UUID()).wav")
        defer { try? FileManager.default.removeItem(at: pictureFile) }
        let tx = CoreTransmitter()
        tx.setCallsign("N0CALL")
        guard tx.setMode(12), let first = tx.encode(rgb: picture), let second = tx.encode(rgb: picture) else {
            return report("純語音 V1/V2", false, "無法產生圖像測試訊號")
        }
        let pictureSignal = Demo.silence(seconds: 0.4) + first.samples + second.samples + tx.finish() + Demo.silence(seconds: 0.5)
        do { try writeTestWAV(pictureSignal, to: pictureFile, rate: NBTV.sampleRate, channels: 1, bits: 16) }
        catch { return report("純語音 V1/V2", false, error.localizedDescription) }
        for layout in [VoiceLayout.voiceOnlyV1, .voiceOnlyV2] {
            let name = layout.title
            let settings = AppSettings(store: nil)
            settings.callsign = "N0CALL"
            settings.sourceKind = .images
            settings.txModeID = 99  // No image model in either voice-only mode.
            settings.voiceSource = .video  // A previous soundtrack preference must not affect microphone-only operation.
            let ptt = RecordingPTT()
            settings.debugPTTDriver = { ptt }
            let model = AppModel(settings: settings, live: true)
            let sent = SampleCollector()
            model.debugUseSimulatedOutput { sent.append($0) }
            model.start()
            defer { model.shutdown() }
            model.setVoiceOnlyLayout(layout)
            model.setVoiceOnly(true)
            guard model.canTransmit, model.sourcePreview == nil else { report(name, false, "缺少圖片時無法發射"); continue }
            let file = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-voice-only-\(UUID()).wav")
            defer { try? FileManager.default.removeItem(at: file) }
            model.startSignalRecording(transmit: true, url: file)
            guard model.signalFiles[true] == file else { report(name, false, "發射訊號錄音沒有開始"); continue }
            func locked() -> Bool {
                model.setVoiceOnly(false)
                model.setVoiceOnlyLayout(layout == .voiceOnlyV1 ? .voiceOnlyV2 : .voiceOnlyV1)
                return model.pureVoiceSelected && !model.canPausePicture && settings.voiceOnlyLayout == layout && model.displayedTransmitVoiceLayout == layout
            }
            model.startTransmit()
            guard model.txPhase == .starting, locked() else { report(name, false, "發射準備中未鎖定快切"); continue }
            guard Demo.wait(timeout: 5, until: { model.voiceTxOn }), model.txVoiceSource == .microphone else {
                report(name, false, "麥克風沒有開始"); continue
            }
            guard locked() else { report(name, false, "發射中未鎖定快切"); continue }
            let speech = speechLike(seconds: 3.2)
            let block = NBTV.sampleRate / 10
            // 模擬輸出按實際時間取樣。先墊 250 ms，主迴圈晚到時補齊，避免斷音觸發通報靜噪。
            let began = ProcessInfo.processInfo.systemUptime
            var spoken = 0
            while spoken < speech.count {
                let elapsed = ProcessInfo.processInfo.systemUptime - began
                let due = min(speech.count, NBTV.sampleRate / 4 + Int(elapsed * Double(NBTV.sampleRate)))
                if due > spoken {
                    model.debugSpeak(Array(speech[spoken..<due]))
                    spoken = due
                }
                if spoken < speech.count { Demo.spin(0.02) }
            }
            Demo.spin(0.1)
            let waveformActive = model.txWaveform.contains { $0.high - $0.low > 0.05 && $0.rms > 0.01 }
            model.stopTransmit()
            guard model.txPhase == .stopping, locked() else { report(name, false, "語音收尾時未鎖定快切"); continue }
            guard Demo.wait(timeout: 6, until: { model.txPhase == .idle }) else { report(name, false, "發射沒有停止"); continue }
            let waveformCleared = model.txWaveform.isEmpty
            Demo.spin(0.1)
            let signal = sent.take()
            guard let rx = VoiceReceiver(layout: layout) else { report(name, false, "語音接收器建立失敗"); continue }
            if layout == .voiceOnlyV2 {
                // 另一台留在影像模式，經過真實接收佇列與通報判斷，不登入公開網站。
                let monitor = RadioEngine()
                monitor.setReceiveMode(.image)
                var reports: [VoiceReport] = []
                var routed = false
                monitor.onRxUpdate = { update in
                    reports += AppModel.reporterSpots(update, pure: nil)
                    if update.voiceSynced == true { routed = true }
                }
                try? monitor.startReceiving(deviceID: nil)
                defer { monitor.stopReceiving() }
                let chunk = NBTV.sampleRate / 2
                for start in stride(from: 0, to: signal.count, by: chunk) {
                    monitor.debugReceive(Array(signal[start..<min(start + chunk, signal.count)]))
                    Demo.spin(0.1)
                }
                let onlyStandard = reports.allSatisfy { report in
                    if case let .radeV2(snr) = report { return snr.isFinite }
                    return false
                }
                guard !reports.isEmpty, !routed, onlyStandard else {
                    report(name, false, "影像模式應只通報標準 RADE V2，不應改變喇叭選路（斷音 \(model.debugVoiceGaps) 次，通報 \(reports.count) 筆，僅標準 V2 \(onlyStandard)，喇叭同步 \(routed)）")
                    continue
                }
            }
            var pcm = [Float]()
            for start in stride(from: 0, to: signal.count, by: block) {
                pcm += rx.process(Array(signal[start..<min(start + block, signal.count)]))
            }
            guard Demo.wait(timeout: 3, until: { model.signalFiles[true] == nil }), FileManager.default.fileExists(atPath: file.path) else {
                report(name, false, "發射訊號錄音沒有存好"); continue
            }
            // A separate station receives the selected version before ever transmitting.
            let receiverSettings = AppSettings(store: nil)
            let receiver = AppModel(settings: receiverSettings, live: true)
            defer { receiver.shutdown() }
            receiver.decodeRecordings([pictureFile])
            guard Demo.wait(timeout: 15, until: { !receiver.decodingRecording }), receiver.history.count == 2 else {
                report(name, false, "一般接收應先解出兩張測試圖"); continue
            }
            let previous = receiver.history.map(\.id)
            receiver.select(receiver.history[1])
            receiverSettings.receiveMode = layout == .voiceOnlyV1 ? .voiceV1 : .voiceV2
            let hidPrevious = receiver.displayedFrame == nil
            receiver.select(receiver.history[0])
            let canBrowse = receiver.displayedFrame?.id == previous[0]
            let speaker = SampleCollector()
            receiver.debugStartReceiving { speaker.append($0) }
            receiver.debugReceive(pictureSignal)
            for start in stride(from: 0, to: signal.count, by: block) {
                receiver.debugReceive(Array(signal[start..<min(start + block, signal.count)]))
            }
            let liveAudible = Demo.wait(timeout: 4, until: { speaker.take().contains { abs($0) > 0.005 } })
            receiver.decodeRecordings([file, pictureFile])
            let finished = Demo.wait(timeout: 15, until: { !receiver.decodingRecording })
            let seconds = receiver.recordingDecode?.voiceSeconds ?? 0
            let pictures = receiver.recordingDecode?.pictures ?? -1
            let untouched = receiver.history.map(\.id) == previous && receiver.displayedFrame == nil
            receiverSettings.receiveMode = .automatic
            receiver.decodeRecordings([pictureFile])
            let resumed = Demo.wait(timeout: 15, until: { !receiver.decodingRecording }) && receiver.recordingDecode?.pictures == 2
            let ok = waveformActive && waveformCleared && hidPrevious && canBrowse && untouched && resumed && liveAudible && finished && seconds > 1 && pictures == 0 && model.txFramesSent == 0 &&
                ptt.take() == [true, false] && rx.status.oversEnded == 1 && pcm.contains { abs($0) > 0.005 }
            report(name, ok, String(format: "純語音錄音 %.2f 秒、%d 張圖片、%d 個結束標記、調變波形 %@；歷史保留、切回圖像解碼：%@", seconds, pictures, rx.status.oversEnded, waveformActive && waveformCleared ? "正常" : "異常", untouched && resumed ? "通過" : "失敗"))
        }
    }

    /// 同時送語音（app 裡有語音的編解碼器時）。用的是 app 真正的狀態物件，音訊輸出、麥克風、喇叭都換成模擬的：
    ///   * 開關開著、選 FM 用的模式：送出去的是合成的訊號——平常的接收機收不到，照同一種版面收的接收機每一張都收得到，
    ///     每張的時間是放慢之後的；語音那一路解得出語音，結尾有「結束」的標記；語音在 360–1220 Hz、畫面在 1335 Hz 以上
    ///   * 把那一段音訊當成收到的交給 app：畫面進了「最近收到」，右側欄知道收到了語音，喇叭有聲音
    ///   * 開關關掉、或選的不是 FM 用的模式：照平常的送
    ///   * split：版面選「短波分頻 V2」、短波的模式 8–14：畫面放慢 1.8 倍，語音與畫面分開——語音解得出來，
    ///     交給 app 接收時每張畫面只進「最近收到」一次
    private static func testVoice(_ image: Data, modeID: Int = 3, split: Bool = false, simulateHF: Bool = false) {
        let name = split ? "模式 \(modeID) 分頻 RADE V2 的發射與接收" : "同時送語音：發射、接收、開關"
        guard Voice.available else {
            report(name, nil, "這份 app 沒有把語音的編解碼器編進來（建置時要加 -DNBTV_VOICE=ON）")
            return
        }
        guard let mode = Modes.find(modeID) else {
            report(name, nil, "app 裡沒有模式 \(modeID) 的模型")
            return
        }
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-voice-\(getpid()).mp4")
        defer { try? FileManager.default.removeItem(at: url) }
        let testSplitModels = split && (11...14).contains(modeID)
        if !testSplitModels {
            guard let cg = NBTV.image(fromRGB: image), Demo.makeVideo(at: url, from: cg, seconds: 4, fps: 10) else {
                return report(name, false, "示範影片做不出來")
            }
        }
        setenv("NBTV_NO_DEVICES", "1", 1)   // 狀態物件啟動時不開輸入裝置與鏡頭
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.sourceKind = testSplitModels ? .images : .video
        settings.loopVideo = true
        settings.txModeID = mode.id
        settings.voiceEnabled = true
        settings.voiceLayout = split ? .hfSplitV2 : .standard
        let ptt = RecordingPTT()
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let sent = SampleCollector()
        model.debugUseSimulatedOutput { sent.append($0) }
        model.start()
        defer { model.shutdown() }
        if !testSplitModels {
            var opened: Bool?
            model.openVideo(url) { opened = $0 }
            guard Demo.wait(timeout: 10, until: { opened != nil }), opened == true, Demo.wait(timeout: 10, until: { model.canTransmit }) else {
                return report(name, false, "影片開不起來，或一直沒有來源畫面")
            }
        }
        var problems: [String] = []
        var details: [String] = []
        let rate = Double(NBTV.sampleRate)

        /// 發射到送出 frames 張為止再按停止，回傳送出去的取樣。發射時用測試語音模擬麥克風。
        /// interruptVoice：先給一段語音，等模擬裝置確實播到缺音，再繼續給。
        /// stall：按了停止、尾巴排進去之後，主執行緒卡住這麼多秒（收尾的那幾步都晚了）；0 是照平常
        func transmit(_ label: String, frames: Int, interruptVoice: Bool = false, stall: Double = 0) -> [Float] {
            _ = sent.take()
            _ = ptt.take()
            let speech = speechLike(seconds: split && modeID == 10 ? 58 : split ? 34 : 30)
            let withVoice = model.voiceWithTransmit
            model.startTransmit()
            var prefixCount = 0
            if interruptVoice {
                prefixCount = NBTV.sampleRate
                if Demo.wait(timeout: 10, until: { model.voiceTxOn }) {
                    // 一秒夠兩種版面開始播，也放得進兩秒的輸出佇列。等播放端遇到缺音，再啟動麥克風計時器。
                    model.debugSpeak(Array(speech.prefix(prefixCount)))
                    if !Demo.wait(timeout: 10, until: { model.debugVoiceStarved }) {
                        problems.append("\(label)：第一段語音送出後，模擬輸出沒有播到缺音")
                    }
                } else {
                    problems.append("\(label)：語音發射沒有啟動")
                }
            } else if withVoice, Demo.wait(timeout: 10, until: { model.voiceTxOn }) {
                prefixCount = NBTV.sampleRate / 4
                model.debugSpeak(Array(speech.prefix(prefixCount)))
            }
            var spoken = prefixCount
            let began = DispatchTime.now().uptimeNanoseconds
            let talker = DispatchSource.makeTimerSource(queue: DispatchQueue(label: "nbtv.selftest.voice"))
            talker.schedule(deadline: .now(), repeating: .milliseconds(20))
            talker.setEventHandler {
                // 照實際經過的時間給：計時器晚了就一次補齊。（每次固定給 20 毫秒的話，計時器一晚語音就愈給愈少，
                // 送出去的語音會一直斷——CI 上比較慢的機器就是這樣。）
                let elapsed = Double(DispatchTime.now().uptimeNanoseconds - began) / 1e9
                let due = min(speech.count, prefixCount + Int(elapsed * rate))
                guard due > spoken else { return }
                model.debugSpeak(Array(speech[spoken..<due]))
                spoken = due
            }
            talker.resume()
            if settings.sourceKind == .images && !settings.loopImages {
                if !Demo.wait(timeout: 35, until: { model.txPhase == .idle }) {
                    problems.append("\(label)：圖片序列送完沒有回到待機")
                    model.abortTransmit()
                }
            } else {
                // 短波影片在第一張開始後按停止，讓它完整送完這張。
                if !Demo.wait(timeout: 30, until: { (split ? model.txFrameProgress > 0 : model.txFramesSent >= frames) || model.txPhase == .idle }) || model.txPhase == .idle {
                    problems.append("\(label)：發射沒有送到第 \(frames) 張")
                }
                model.stopTransmit()
            }
            if stall > 0 {
                Demo.spin(0.15)   // 讓尾巴排進輸出佇列
                Thread.sleep(forTimeInterval: stall)
            }
            let stopTimeout = split ? mode.pictureSeconds(groups: settings.hqGroups) * settings.voiceLayout.slowFactor + 5 : 15
            if !Demo.wait(timeout: stopTimeout, until: { model.txPhase == .idle }) { problems.append("\(label)：按了停止之後還沒有回到待機") }
            talker.cancel()
            Demo.spin(0.3)   // PTT 的放開在背景佇列上做
            let keyed = ptt.take()
            if keyed != [true, false] {
                problems.append("\(label)：PTT 不是「按下一次、放開一次」（實際是\(keyed.isEmpty ? "沒有動過" : keyed.map { $0 ? "按下" : "放開" }.joined(separator: "、"))）")
            }
            return sent.take()
        }
        /// 把一段送出去的訊號交給語音的接收端：解出來的語音、有沒有同步過、同步時的訊雜比、收到幾次「結束」的標記
        func listen(_ samples: [Float], layout: VoiceLayout = .standard) -> (heard: [Float], everSynced: Bool, snrDb: Double, oversEnded: Int)? {
            guard let voice = VoiceReceiver(layout: layout) else { return nil }
            var heard: [Float] = []
            var everSynced = false
            var snrDb = 0.0
            let chunk = NBTV.sampleRate / 50
            var position = 0
            while position < samples.count {
                heard += voice.process(Array(samples[position..<min(position + chunk, samples.count)]))
                let now = voice.status
                if now.synced {
                    everSynced = true
                    snrDb = now.snrDb   // 同步時的訊雜比（訊號沒了之後的讀數沒有意義）
                }
                position += chunk
            }
            return (heard, everSynced, snrDb, voice.status.oversEnded)
        }
        /// samples 裡 low–high Hz 的功率佔全部的幾成
        func share(_ samples: [Float], _ low: Double, _ high: Double) -> Double {
            var inside = 0.0, total = 0.0
            for row in Demo.monitorRows(samples) {
                for (bin, db) in row.enumerated() {
                    let power = pow(10.0, Double(db) / 10), hz = Double(bin) * NBTV.spectrumMaxHz / Double(NBTV.spectrumBins - 1)
                    total += power
                    if hz >= low, hz <= high { inside += power }
                }
            }
            return total > 0 ? inside / total : 0
        }

        func replay(_ samples: [Float]) -> Bool {
            var sawVoice = false
            let step = NBTV.sampleRate / 5
            for at in stride(from: 0, to: samples.count, by: step) {
                model.debugReceive(Array(samples[at..<min(at + step, samples.count)]))
                Demo.spin(0.015)
                sawVoice = sawVoice || model.voiceRxSynced
            }
            model.debugReceive(Demo.silence(seconds: 4))
            Demo.spin(0.3)
            return sawVoice
        }

        if testSplitModels {
            let layout = VoiceLayout.hfSplitV2
            let pictureSeconds = [4.896, 1.872, 4.896, 1.200][modeID - 11]
            let pictureSamples = Int((pictureSeconds * rate).rounded())
            let folder = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-split-models-\(UUID().uuidString)", isDirectory: true)
            defer { try? FileManager.default.removeItem(at: folder) }
            try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
            guard let coffee = Demo.testImage("coffee") else { return report(name, false, "找不到內附測試圖") }
            var pictures: [Data] = []
            for (i, rgb) in [image, colorBars(), coffee].enumerated() {
                let file = folder.appendingPathComponent("\(i).png")
                guard let cg = NBTV.image(fromRGB: rgb), Demo.writeImage(cg, to: file),
                      let loaded = ImageSequenceSource.load(file),
                      let scaled = FrameScaler.scale(loaded.image, mode: settings.scaleMode, size: mode.pictureSize) else {
                    return report(name, false, "無法建立分頻收發測試圖")
                }
                pictures.append(scaled)
            }
            settings.loopImages = false
            guard model.openImages([folder]) == pictures.count, Demo.wait(timeout: 10, until: { model.canTransmit }),
                  model.voiceWithTransmit, layout.supports(mode) else { return report(name, false, "無法開始分頻發射") }
            guard let weights = LearnedModel.find(modeID: modeID) else {
                return report(name, false, "缺少模式 \(modeID) 的模型")
            }
            let modelID = nbtv_model_id(weights.handle)
            model.selectImage(0)
            let previewTx = CoreTransmitter()
            guard previewTx.setMode(modeID) else {
                return report(name, false, "無法選擇預覽的模型")
            }
            let expectedPreviews = pictures.compactMap { previewTx.encode(rgb: $0)?.preview }
            var previews: [Data] = []
            let subscription = model.$txPreview.compactMap { bytes(of: $0) }.sink { previews.append($0) }
            let signal = transmit(weights.name, frames: pictures.count) + Demo.silence(seconds: 0.5)
            subscription.cancel()
            if previews != expectedPreviews || previews.count != pictures.count { problems.append("\(weights.name)：發射預覽與這份模型的參考畫面不符") }
            if model.txFramesSent != pictures.count || Int((model.txFrameProgress * rate).rounded()) != pictureSamples {
                problems.append("\(weights.name)：每張取樣數或送圖數不符")
            }
            let speaker = SampleCollector()
            model.debugStartReceiving { speaker.append($0) }
            let before = model.history.count
            let synced = replay(signal)
            let frames = Array(model.history.prefix(model.history.count - before).reversed())
            let order = frames.compactMap { frame -> Int? in
                guard let rgb = bytes(of: frame.image) else { return nil }
                return pictures.indices.min { difference(rgb, pictures[$0]) < difference(rgb, pictures[$1]) }
            }
            if order != Array(pictures.indices) || !frames.allSatisfy({
                $0.modeID == modeID && $0.callsign == settings.callsign && $0.decodedModelID == modelID
                    && $0.modelName == weights.name && Int(($0.pictureSeconds * rate).rounded()) == pictureSamples
            }) { problems.append("\(weights.name)：收到 \(frames.count) 張，順序 \(order)，實際模型 \(frames.map(\.modelName))") }
            let heard = listen(signal, layout: layout)
            let seconds = Double(heard?.heard.count ?? 0) / rate
            if !synced || heard?.oversEnded != 1 || seconds < 1 || Demo.power(speaker.take()) <= 1e-7 {
                problems.append("\(weights.name)：語音同步、喇叭或結束標記不符")
            }
            details.append(String(format: "%@ 收到 %d 張、每張 %.3f 秒、語音 %.2f 秒", weights.name, frames.count, pictureSeconds, seconds))
            if modeID == 14, frames.count == 3 {
                // 手選不相鄰的兩張，影片應只保留這兩張對應的語音。
                let clips = [frames[0], frames[2]]
                let url = folder.appendingPathComponent("received-voice.mp4")
                var exported: Result<SequenceVideo.Summary, Error>?
                model.exportSequence(clips, to: url, manualSelection: true) { exported = $0 }
                guard Demo.wait(timeout: 45, until: { exported != nil }), case .success? = exported,
                      let video = readVideo(url), let audio = readExportedAudio(url) else {
                    return report(name, false, "收到語音的兩張圖無法匯出或讀回 MP4：\(String(describing: exported))")
                }
                // 逐段比對有損 AAC 解碼後的波形。兩段共用一個編碼器延遲，跳過接縫與起訖的填充。
                let sampleRate = ReceivedSpeechWindow.sampleRate
                let count = Int((pictureSeconds * Double(sampleRate)).rounded())
                let secondStart = Int(((pictureSeconds * Double(SequenceVideo.frameRate)).rounded() * Double(sampleRate) / Double(SequenceVideo.frameRate)).rounded())
                let sourcePCM = frames.compactMap { try? $0.receivedSpeech?.samples(in: 0..<count) }
                guard sourcePCM.count == 3 else { return report(name, false, "收到的圖片缺少對應的 RADE 語音") }
                func correlation(_ ref: [Int16], at start: Int) -> Double {
                    var dot = 0.0, a2 = 0.0, b2 = 0.0
                    for i in stride(from: sampleRate / 6, to: ref.count - sampleRate / 6, by: 8) {
                        guard audio.pcm.indices.contains(start + i) else { return 0 }
                        let a = Double(ref[i]), b = Double(audio.pcm[start + i])
                        dot += a * b; a2 += a * a; b2 += b * b
                    }
                    return a2 * b2 > 0 ? dot / sqrt(a2 * b2) : 0
                }
                var bestLag = 0, best = -1.0
                for lag in -(sampleRate / 8)...(sampleRate / 8) {
                    let r = correlation(sourcePCM[0], at: lag)
                    if r > best { best = r; bestLag = lag }
                }
                let kept = correlation(sourcePCM[2], at: secondStart + bestLag)
                let skipped = correlation(sourcePCM[1], at: secondStart + bestLag)
                if best < 0.70 || kept < 0.70 || kept < skipped + 0.15 {
                    problems.append(String(format: "匯出語音和第1、3張的波形相關為 %.3f、%.3f；與跳過的第2張為 %.3f（位移 %d 個取樣）",
                                           best, kept, skipped, bestLag))
                }
                if let directory = ProcessInfo.processInfo.environment["NBTV_SELFTEST_EXPORT_DIR"] {
                    do {
                        let target = URL(fileURLWithPath: directory, isDirectory: true)
                        try FileManager.default.createDirectory(at: target, withIntermediateDirectories: true)
                        let stem = "mode14-RX-\(UUID().uuidString)"
                        try FileManager.default.copyItem(at: url, to: target.appendingPathComponent(stem + ".mp4"))
                        print("[selftest] 收到語音的 MP4：\(target.appendingPathComponent(stem + ".mp4").path)")
                    } catch { problems.append("保存 MP4 測試樣本失敗：\(error.localizedDescription)") }
                }
                if video.codec != "avc1" || audio.codec != kAudioFormatMPEG4AAC || audio.power < 1e-7
                    || abs(video.seconds - 2 * pictureSeconds) > 0.12 || abs(audio.seconds - video.seconds) > 0.12 {
                    problems.append(String(format: "MP4 讀回視訊 %@ %.3f 秒；音訊格式 %@、%.3f 秒、平均功率 %.6f",
                                           video.codec, video.seconds, String(describing: audio.codec), audio.seconds, audio.power))
                } else {
                    details.append(String(format: "手選第 1、3 張匯出 H.264／AAC，影像 %.3f 秒、語音 %.3f 秒，兩段與所收語音相關 %.3f／%.3f", video.seconds, audio.seconds, best, kept))
                }
            }
            report(name, problems.isEmpty, (details + problems).joined(separator: "；"))
            if simulateHF {
                var spec = Demo.HfChannelSpec.mpp(snrDb: 16)
                spec.offsetHz = -8
                spec.passbandHighHz = 2700
                spec.seed = 20261202
                let active = signal.dropFirst(NBTV.sampleRate).prefix(2 * NBTV.sampleRate)
                let faded = Demo.hfChannel(signal, signalPower: Demo.power(Array(active)), spec: spec)
                model.debugStartReceiving { speaker.append($0) }
                let before = model.history.count
                let synced = replay(faded)
                let frames = model.history.prefix(model.history.count - before)
                let valid = frames.filter { $0.callsign == settings.callsign }
                let ok = !valid.isEmpty && valid.allSatisfy { $0.modeID == modeID && $0.decodedModelID == modelID }
                    && synced && Demo.power(speaker.take()) > 1e-7
                report("模式 \(modeID) 分頻短波通道模擬（\(weights.name)）", ok,
                       "2 ms／1 Hz、16 dB、−8 Hz、300–2700 Hz，\(pictures.count) 張中收到 \(valid.count) 張畫面")
            }
            return
        }

        if split {
            let layout = settings.voiceLayout
            let expectedGroups = modeID == 8 ? 2 : modeID == 9 ? 4 : 11
            let singleName = LearnedModel.singleGroupNames[modeID] ?? ""
            let singleSeconds = modeID == 9 ? 4.608 : 4.896
            let expectedSingleSamples = Int((singleSeconds * rate).rounded())
            let compatible = Modes.all.allSatisfy { layout.supports($0) == !$0.fm }
            if !model.voiceWithTransmit || !compatible || VoiceLayout.stored("overlay") != .hfSplitV2
                || layout.codec != NBTV_VOICE_RADE_V2 || layout.gapSamples != 1920
                || layout.startSeconds != VoiceLayout.standard.startSeconds || layout.endSeconds != VoiceLayout.standard.endSeconds {
                problems.append("短波 V2 的模式、語音時序或舊版設定對應有誤")
            }
            let signal = transmit(name, frames: 1) + Demo.silence(seconds: 0.5)
            // 最後一次進度是輸出裝置播完這張圖片的取樣長度。整段混音另含 PTT、語音尾碼與停機前的靜音。
            let duration = model.txFrameProgress
            let pictureSamples = Int((duration * rate).rounded())
            let expectedSeconds = modeID == 8 ? 9.792 : modeID == 9 ? 18.000 : 53.856
            let expectedSamples = Int((expectedSeconds * rate).rounded())
            if model.txFramesSent != 1 || pictureSamples != expectedSamples {
                problems.append("送出 \(model.txFramesSent) 張，畫面 \(pictureSamples) 個取樣，預期 1 張、\(expectedSamples) 個取樣")
            }
            let voice = listen(signal, layout: layout)
            let heard = Double(voice?.heard.count ?? 0) / rate
            let markerOK = voice?.oversEnded == 1
            if voice?.everSynced != true || !markerOK || heard < expectedSeconds - 3 {
                problems.append("V2 語音解出 \(heard) 秒，收到 \(voice?.oversEnded ?? 0) 次結束標記")
            }
            if split {
                let lowBand = share(signal, 340, 1240), highBand = share(signal, 1320, 2630)
                if abs(layout.slowFactor - 1.8) > 0.00001 || nbtv_duplex_voice_low_hz(layout.code) != 360
                    || nbtv_duplex_voice_high_hz(layout.code) != 1220 || nbtv_duplex_picture_low_hz(layout.code) != 1335
                    || layout.pictureHighHz.rounded() != 2611 || lowBand < 0.20 || highBand < 0.20 || lowBand + highBand < 0.97 {
                    problems.append(String(format: "分頻不符：語音頻段佔 %.0f%%、影像頻段佔 %.0f%%", lowBand * 100, highBand * 100))
                }
            }
            // 用真正的圖片序列送兩張不同內容，比對每張單組音訊的長度以及收到圖片的順序。
            var references: [Data] = []
            var singleSignal: [Float] = []
            let folder = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-single-\(UUID().uuidString)", isDirectory: true)
            defer { if split { try? FileManager.default.removeItem(at: folder) } }
            if split {
                if !settings.hfSplitSingleModes.isEmpty { problems.append("新設定預設應為原版多組") }
                try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
                for (i, rgb) in [image, colorBars()].enumerated() {
                    let file = folder.appendingPathComponent("\(i).png")
                    guard let cg = NBTV.image(fromRGB: rgb), Demo.writeImage(cg, to: file),
                          let ref = FrameScaler.scale(cg, mode: settings.scaleMode, size: mode.pictureSize) else {
                        return report(name, false, "無法建立單組測試的圖片序列")
                    }
                    references.append(ref)
                }
                settings.hfSplitSingleModes.insert(modeID)
                model.setSourceKind(.images)
                settings.loopImages = false
                guard model.openImages([folder]) == 2, Demo.wait(timeout: 10, until: { model.canTransmit }) else {
                    return report(name, false, "單組測試的圖片序列無法發射")
                }
                singleSignal = transmit("單組連送兩張", frames: 2) + Demo.silence(seconds: 0.5)
                let singleSamples = Int((model.txFrameProgress * rate).rounded())
                let expectedDifference = 2 * expectedSingleSamples - expectedSamples
                let actualDifference = singleSignal.count - signal.count
                if model.txFramesSent != 2 || singleSamples != expectedSingleSamples
                    || abs(actualDifference - expectedDifference) > NBTV.sampleRate {
                    problems.append("單組送出 \(model.txFramesSent) 張、每張 \(singleSamples) 個取樣（預期 \(expectedSingleSamples)），總長差 \(actualDifference)（預期 \(expectedDifference)）")
                }
            }
            let speaker = SampleCollector()
            model.debugStartReceiving { speaker.append($0) }
            // 發射選 FM 時，發射版面應自動改回 FM 標準版面（不可沿用短波分頻），接收端仍應自動辨識這張短波 HQ 圖與其中的 RADE 語音。
            settings.txModeID = 15
            Demo.spin(0.1)
            if VoiceLayout.hfSplitV2.supports(Modes.find(15)) || model.requestedTransmitVoiceLayout != .standard {
                problems.append("FM 模式 15 應自動改用 FM 標準版面，不可使用短波分頻版面發射")
            }
            let sawVoice = replay(signal)
            let frame = model.history.first
            let groups = frame?.hqReceived ?? 0
            if model.history.count != 1 || frame?.modeID != modeID || frame?.callsign != settings.callsign
                || frame?.hqGroups != expectedGroups || groups != expectedGroups || frame?.modelName != mode.modelName {
                problems.append("收到 \(model.history.count) 張，最新一張 \(groups)/\(expectedGroups) 組")
            }
            if let frame, Int((frame.pictureSeconds * rate).rounded()) != expectedSamples {
                problems.append("接收歷史計算的每張秒數與空中時間不符")
            }
            if !sawVoice || model.voiceRxSynced || Demo.power(speaker.take()) < 1e-7 { problems.append("接收時的語音狀態或喇叭輸出有誤") }
            settings.txModeID = modeID
            Demo.spin(0.1)
            if model.requestedTransmitVoiceLayout != .hfSplitV2 { problems.append("切回模式 \(modeID) 後沒有恢復短波分頻發射") }
            report(name, problems.isEmpty, problems.isEmpty ? String(format: "畫面 %d/%d 組、%.3f 秒，語音解出 %.2f 秒並收到結束標記", groups, expectedGroups, duration, heard) : problems.joined(separator: "；"))
            if split {
                settings.hfSplitSingleModes.remove(modeID)
                let before = model.history.count
                let singleSynced = replay(singleSignal)
                let received = Array(model.history.prefix(2).reversed())
                let good = received.allSatisfy { frame in
                    frame.modeID == modeID && frame.callsign == settings.callsign && frame.modelName == singleName
                        && frame.hqGroups == 1 && frame.hqReceived == 1 && Int((frame.pictureSeconds * rate).rounded()) == expectedSingleSamples
                }
                let order = received.compactMap { frame -> Int? in
                    guard let rgb = bytes(of: frame.image) else { return nil }
                    return references.indices.min { difference(rgb, references[$0]) < difference(rgb, references[$1]) }
                }
                let singleVoice = listen(singleSignal, layout: layout)
                let seconds = Double(singleVoice?.heard.count ?? 0) / rate
                let sequenceOK = received.count == 2 && received[0].sequence >= 0 && received[1].sequence == ((received[0].sequence + 1) & 15)
                let audioOK = singleSynced && !model.voiceRxSynced && Demo.power(speaker.take()) > 1e-7
                    && singleVoice?.everSynced == true && singleVoice?.oversEnded == 1 && seconds > 8
                let ok = model.history.count == before + 2 && good && order == [0, 1] && sequenceOK && audioOK
                report("模式 \(modeID) 同一分頻接收機先收原 \(expectedGroups) 組再收微調單組", ok,
                       String(format: "收到 %d 張，圖片順序 %@，組數 %@，模型 %@，每張 %.3f 秒，語音 %.2f 秒，結束標記 %d 次",
                              model.history.count - before, String(describing: order), received.map { "\($0.hqReceived)/\($0.hqGroups)" }.joined(separator: "、"),
                              received.map(\.modelName).joined(separator: "、"), received.first?.pictureSeconds ?? 0, seconds, singleVoice?.oversEnded ?? 0))
            }
            if simulateHF {
                var spec = Demo.HfChannelSpec.mpp(snrDb: 12)
                spec.offsetHz = -8
                spec.passbandHighHz = 2700
                spec.seed = 20261202
                for (samples, expectedPictures, groupCount, modelName) in [
                    (signal, 1, expectedGroups, mode.modelName), (singleSignal, 2, 1, singleName)
                ] {
                    let active = samples.dropFirst(NBTV.sampleRate).prefix(8 * NBTV.sampleRate)
                    let faded = Demo.hfChannel(samples, signalPower: Demo.power(Array(active)), spec: spec)
                    model.debugStartReceiving { speaker.append($0) }
                    let before = model.history.count
                    let synced = replay(faded)
                    let rx = listen(faded, layout: layout)
                    let decoded = Double(rx?.heard.count ?? 0) / rate
                    let n = model.history.count - before
                    let frames = model.history.prefix(n)
                    let ok = n == expectedPictures && frames.allSatisfy {
                        $0.modeID == modeID && $0.callsign == settings.callsign && $0.modelName == modelName
                            && $0.hqGroups == groupCount && $0.hqReceived > 0
                    } && synced && decoded > 1.5 && Demo.power(speaker.take()) > 1e-7
                    report("模式 \(modeID) 分頻短波通道模擬（\(modelName)）", ok, String(format: "2 ms／1 Hz、12 dB、−8 Hz、300–2700 Hz，收到 %d 張（%@），語音 %.2f 秒、結束標記 %d 次",
                           n, frames.map { "\($0.hqReceived)/\($0.hqGroups)" }.joined(separator: "、"), decoded, rx?.oversEnded ?? 0))
                }
            }
            return
        }

        // 1. 開關開著、FM 用的模式：和語音一起送
        // 圖片本身的長度取自已播完的最後一幀。用接收端的 12 kHz 起點逐對檢查幀距，
        // 排除 PTT 開頭、可變的語音結束標記收尾及模擬裝置停機前的靜音。
        func checkPictureTiming(_ frames: [DecodedFrame], factor: Double, label: String) -> Double {
            let duration = model.txFrameProgress
            let expected = mode.frameSeconds * factor
            let samples = Int((duration * rate).rounded())
            let expectedSamples = Int((expected * rate).rounded())
            if samples != expectedSamples {
                problems.append("\(label)：最後一張播出 \(samples) 個取樣，應為 \(expectedSamples)")
            }
            for (previous, current) in zip(frames, frames.dropFirst()) {
                let interval = Double(current.startSample - previous.startSample) * factor / Double(NBTV_DUPLEX_PICTURE_RATE)
                if abs(interval - expected) > 0.1 {
                    problems.append(String(format: "%@：第 %d、%d 幀起點相隔 %.3f 秒，應為 %.3f 秒",
                                           label, previous.sequence, current.sequence, interval, expected))
                }
            }
            return duration
        }
        if !model.voiceWithTransmit { problems.append("開關開著、選的是模式 \(mode.id)，卻不算「和語音一起送」") }
        let together = transmit("和語音一起送", frames: 3) + Demo.silence(seconds: 0.5)
        let plain = Demo.receive(together).flatMap(\.frames).filter { $0.decoded }
        if !plain.isEmpty { problems.append("和語音一起送的訊號，平常的接收機卻收到了 \(plain.count) 張") }
        let duplexReceiver = CoreReceiver()
        duplexReceiver.setDuplex(.standard)
        let shared = Demo.receive(together, receiver: duplexReceiver).flatMap(\.frames).filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }
        if shared.count < 3 || shared.count != model.txFramesSent {
            problems.append("和語音一起送：照同一種版面收到 \(shared.count) 張，app 說送了 \(model.txFramesSent) 張")
        }
        let perFrame = checkPictureTiming(shared, factor: VoiceLayout.standard.slowFactor, label: "和語音一起送")
        var heard: [Float] = []
        var voiceStatus = (synced: false, snrDb: 0.0, oversEnded: 0)
        var everSynced = false
        if let result = listen(together) {
            heard = result.heard
            everSynced = result.everSynced
            voiceStatus.snrDb = result.snrDb
            voiceStatus.oversEnded = result.oversEnded
        } else {
            problems.append("語音的接收端建不起來")
        }
        let heardSeconds = Double(heard.count) / rate
        if !everSynced || heardSeconds < 1.5 { problems.append(String(format: "語音那一路只解出 %.1f 秒的語音（%@同步過）", heardSeconds, everSynced ? "" : "沒有")) }
        if voiceStatus.oversEnded != 1 { problems.append("語音的結尾收到 \(voiceStatus.oversEnded) 次「結束」的標記，應該是 1 次") }
        if Demo.power(heard) < 1e-6 { problems.append("解出來的語音是靜音") }
        let voiceShare = share(together, 340, 1240), pictureShare = share(together, 1320, 2900)
        if voiceShare < 0.25 || pictureShare < 0.25 || voiceShare + pictureShare < 0.97 {
            problems.append(String(format: "頻譜不對：語音那一段佔 %.0f%%、畫面那一段佔 %.0f%%", voiceShare * 100, pictureShare * 100))
        }
        details.append(String(format: "和語音一起送 %d 張都收到（每張 %.2f 秒），平常的接收機收不到；語音解出 %.1f 秒、訊雜比 %.0f dB、「結束」標記 %d 次；"
                                  + "功率：語音那一段 %.0f%%、畫面那一段 %.0f%%",
                              shared.count, perFrame, heardSeconds, voiceStatus.snrDb, voiceStatus.oversEnded, voiceShare * 100, pictureShare * 100))
        // 這一段訊號在語音結束之前停三個數據幀再接著送：對方不必重新同步，「結束」的標記照樣收到。
        // （輸出在語音的佇列空掉之後，就是等到停的長度是數據幀的整數倍才接回去——見下面的第 7 步。）
        let frameSamples = VoiceLayout.standard.gapSamples
        if frameSamples <= 0 {
            problems.append("語音的數據幀長度是 \(frameSamples)")
        } else {
            let at = max(0, together.count - Int((0.5 + VoiceLayout.standard.endSeconds + 0.25) * rate))
            let paused = Array(together[..<at]) + [Float](repeating: 0, count: 3 * frameSamples) + Array(together[at...])
            let ends = listen(paused)?.oversEnded ?? 0
            if ends != 1 { problems.append("訊號在結尾前停三個數據幀（\(3 * frameSamples) 個取樣）：語音的結尾收到 \(ends) 次「結束」的標記，應該是 1 次") }
        }

        // 2. 把這一段當成收到的交給 app：畫面進「最近收到」、知道收到了語音、喇叭有聲音
        let speaker = SampleCollector()
        let before = model.history.count
        model.debugStartReceiving { speaker.append($0) }
        var sawVoice = false, voiceSnr: Double?
        let block = NBTV.sampleRate / 5
        var position = 0
        while position < together.count {
            model.debugReceive(Array(together[position..<min(position + block, together.count)]))
            Demo.spin(0.12)   // 讓畫面的更新（每 0.1 秒）跑到
            if model.voiceRxSynced {
                sawVoice = true
                voiceSnr = model.voiceRxSnrDb ?? voiceSnr
            }
            position += block
        }
        model.debugReceive(Demo.silence(seconds: 4))   // 訊號沒了：語音那一路要回到「沒有收到」
        Demo.spin(0.3)
        let received = model.history.count - before
        if received != shared.count { problems.append("交給 app 接收：「最近收到」多了 \(received) 張，應該是 \(shared.count) 張") }
        if !sawVoice { problems.append("交給 app 接收：右側欄一直不知道收到了語音") }
        if model.voiceRxSynced { problems.append("訊號沒了之後，右側欄還顯示收到語音") }
        let played = speaker.take()
        if Demo.power(played) < 1e-7 { problems.append("交給 app 接收：喇叭沒有聲音") }
        details.append(String(format: "app 接收：%d 張進了「最近收到」、右側欄顯示收到語音（訊雜比 %.0f dB）、喇叭有聲音", received, voiceSnr ?? 0))

        // 3. 發射中語音來不及：送出去的語音會停一下再接著送。停的長度是數據幀的整數倍，
        //    對方不必重新同步；語音比平常晚了，「結束」的標記還是要送完才放開 PTT（app 會多補一點靜音等它）
        let choppy = transmit("語音來不及", frames: 3, interruptVoice: true) + Demo.silence(seconds: 0.5)
        let gaps = model.debugVoiceGaps
        let choppyResult = listen(choppy)
        if gaps < 1 { problems.append("語音來不及：語音的佇列應該空掉過，卻沒有") }
        if (choppyResult?.oversEnded ?? 0) != 1 {
            problems.append("語音來不及（中途停了 \(gaps) 次）：語音的結尾收到 \(choppyResult?.oversEnded ?? 0) 次「結束」的標記，應該是 1 次")
        }
        if Double(choppyResult?.heard.count ?? 0) / rate < 1.5 { problems.append("語音來不及：對方只解出不到 1.5 秒的語音") }
        details.append("語音來不及（中途停了 \(gaps) 次再接上）：對方照樣解得出語音、收到「結束」標記")

        // 4. 按了停止、尾巴排進去之後主執行緒卡住兩秒：語音收尾的那一步晚了，「結束」的標記還是要送完才放開 PTT
        let stalled = transmit("收尾時卡住", frames: 2, stall: 2.0) + Demo.silence(seconds: 0.5)
        let stalledEnds = listen(stalled)?.oversEnded ?? 0
        if stalledEnds != 1 { problems.append("收尾時主執行緒卡住兩秒：語音的結尾收到 \(stalledEnds) 次「結束」的標記，應該是 1 次") }
        details.append("收尾時主執行緒卡住兩秒：「結束」標記照樣送完")

        // 5. 開關關掉：照平常的送
        settings.voiceEnabled = false
        Demo.spin(0.1)
        if model.voiceWithTransmit { problems.append("開關關掉了還算「和語音一起送」") }
        let alone = transmit("開關關掉", frames: 2) + Demo.silence(seconds: 0.5)
        let aloneFrames = Demo.receive(alone).flatMap(\.frames).filter { $0.decoded && $0.headerOK }
        if aloneFrames.count < 2 || aloneFrames.count != model.txFramesSent {
            problems.append("開關關掉之後，平常的接收機收到 \(aloneFrames.count) 張，app 送了 \(model.txFramesSent) 張")
        }
        let aloneVoice = share(alone, 340, 1240)
        // 平常的訊號佔 352–2648 Hz，語音那一段本來就有畫面的載波；看的是每張的時間回到原來的
        let alonePerFrame = checkPictureTiming(aloneFrames, factor: 1, label: "開關關掉")
        details.append(String(format: "開關關掉：照平常的送，%d 張、每張 %.2f 秒（360–1220 Hz 佔 %.0f%%）", aloneFrames.count, alonePerFrame, aloneVoice * 100))

        // 6. 開關開著，切到短波模式（模式 12）：自動改用短波分頻 V2 與語音一起送（不再沿用 FM 標準版面）
        settings.voiceEnabled = true
        if let hf = Modes.find(12) {
            settings.txModeID = hf.id
            Demo.spin(0.1)
            if VoiceLayout.standard.supports(hf) || model.requestedTransmitVoiceLayout != .hfSplitV2 || !model.voiceWithTransmit {
                problems.append("模式 \(hf.id) 不是 FM 用的，啟用疊加語音時應自動切換為短波分頻 V2 並與語音一起送")
            }
            let other = transmit("模式 \(hf.id)", frames: 1) + Demo.silence(seconds: 0.5)
            let otherPlain = Demo.receive(other).flatMap(\.frames).filter { $0.decoded && $0.headerOK }
            if !otherPlain.isEmpty { problems.append("模式 \(hf.id) 以短波分頻 V2 發射時，平常的非分頻接收機不應解出畫面") }
            let hfReceiver = CoreReceiver()
            hfReceiver.setDuplex(.hfSplitV2)
            let hfFrames = Demo.receive(other, receiver: hfReceiver).flatMap(\.frames).filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }
            let hfVoice = listen(other, layout: .hfSplitV2)
            if hfFrames.isEmpty || hfVoice?.everSynced != true || hfVoice?.oversEnded != 1 || Demo.power(hfVoice?.heard ?? []) < 1e-7 {
                problems.append("模式 \(hf.id) 自動切換短波分頻 V2 後，分頻接收機未能收齊畫面或 RADE V2 語音")
            }
            details.append("模式 \(hf.id) 啟用疊加語音：自動改用短波分頻 V2，收到 \(hfFrames.count) 張畫面與 RADE V2 語音")
        }

        // 7. 輸出的語音佇列中途空掉：下一段語音接回去的時候，停的長度是那個單位（RADE V2 的一個數據幀）的整數倍
        //    （直接看輸出，不經過整個發射流程）
        for layout in [VoiceLayout.standard] {
            let frameSamples = layout.gapSamples
            guard frameSamples > 0 else {
                problems.append("語音中途停的單位是 \(frameSamples)（\(layout.rawValue)）")
                continue
            }
            let output = AudioOutput(queueSeconds: 8)
            let played = SampleCollector()
            output.simulated = true
            output.simulatedSink = { played.append($0) }
            output.gain = 1
            output.setVoiceTiming(layout)
            if (try? output.start(deviceID: 0)) != nil {
                let piece = Int(0.3 * rate)
                /// 等語音的佇列播完（最多等五秒），再多等一下
                func drained(then extra: Double) {
                    let deadline = Date().addingTimeInterval(5)
                    while output.voiceQueuedSamples > 0, Date() < deadline { Thread.sleep(forTimeInterval: 0.01) }
                    Thread.sleep(forTimeInterval: extra)
                }
                output.enqueue([Float](repeating: 0, count: Int(6 * rate)))    // 畫面那一半：內容不重要
                output.enqueueVoice([Float](repeating: 0.5, count: piece))      // 第一段語音
                drained(then: 0.2)                                               // 播完，佇列空了一陣子
                output.enqueueVoice([Float](repeating: -0.5, count: piece))     // 第二段
                drained(then: 0.1)
                output.stop()
                let trace = played.take()
                if let last = trace.lastIndex(where: { $0 > 0.25 }), let next = trace.firstIndex(where: { $0 < -0.25 }), next > last {
                    let gap = next - last - 1
                    if gap <= 0 || gap % frameSamples != 0 { problems.append("語音的佇列空掉之後，停了 \(gap) 個取樣才接回去，不是那個單位（\(frameSamples)）的整數倍") }
                    details.append("語音的佇列空掉之後停了 \(gap) 個取樣（\(gap / frameSamples) 個單位，每個 \(frameSamples)）才接回去")
                } else {
                    problems.append("語音的佇列空掉之後：兩段語音沒有都播出來")
                }
            } else {
                problems.append("模擬的輸出開不起來")
            }
        }

        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
    }

    // MARK: 發射中的保險

    /// 測試用的 PTT：按下或放開時可以丟出指定的錯誤；每一次呼叫都記下來。
    private final class FailingPTT: PTTDriver {
        var keyDownError: Error?
        var keyUpError: Error?
        private let lock = NSLock()
        private var states: [Bool] = []
        func key(_ on: Bool) throws {
            lock.lock()
            states.append(on)
            lock.unlock()
            if let error = on ? keyDownError : keyUpError { throw error }
        }
        func take() -> [Bool] {
            lock.lock()
            defer { lock.unlock() }
            let result = states
            states.removeAll()
            return result
        }
    }

    /// 發射中出狀況時不可以讓 PTT 一直按著。用的是 app 真正的狀態物件，音訊輸出換成模擬的裝置、PTT 換成記錄用的：
    ///   * 輸出裝置中途不再來取取樣（USB 音效卡斷線）：超過時限自動停止、放開 PTT、底列寫出原因；
    ///     已經按了停止、正在等這一張送完的時候停住也一樣
    ///   * 「結束發射中」再按一次發射鈕：立刻停止（半秒內連按的不算）；之後照常可以發射，送出的幀解得回來
    ///   * 電腦即將睡眠：通知一處理完，發射就已經停了、PTT 也已經放開了（不必等任何背景的工作）
    ///   * PTT 的指令說不準有沒有放開（放開失敗、按下沒有得到確認）時跳出警告；確定沒按著的不警告
    private static func testTransmitSafety(_ image: Data) {
        let name = "發射中的保險：輸出停住、立刻停止、電腦睡眠、PTT 指令失敗"
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-safety-\(getpid()).mp4")
        defer { try? FileManager.default.removeItem(at: url) }
        guard let cg = NBTV.image(fromRGB: image), Demo.makeVideo(at: url, from: cg, seconds: 3, fps: 10) else {
            report(name, false, "示範影片做不出來")
            return
        }
        setenv("NBTV_NO_DEVICES", "1", 1)   // 狀態物件啟動時不開輸入裝置與鏡頭
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.sourceKind = .video
        settings.loopVideo = true    // 不會自己停，要按停止
        settings.txModeID = 11       // 模式 11：每張 2.72 秒，「結束發射中」夠久，來得及再按一次
        let ptt = RecordingPTT()
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let sent = SampleCollector()
        model.start()
        defer { model.shutdown() }
        var opened: Bool?
        model.openVideo(url) { opened = $0 }
        guard Demo.wait(timeout: 10, until: { opened != nil }), opened == true, Demo.wait(timeout: 10, until: { model.canTransmit }) else {
            report(name, false, "影片開不起來，或一直沒有來源畫面")
            return
        }
        let normalStall = AppModel.outputStallSeconds
        AppModel.outputStallSeconds = 1.0   // 測試時不必真的等三秒
        defer { AppModel.outputStallSeconds = normalStall }
        let stallNotice = L("音訊輸出裝置沒有回應（可能被拔掉了），已停止發射並放開 PTT")
        var problems: [String] = [], details: [String] = []

        /// 開始發射，等到真的在送、而且送了至少 seconds 秒
        func transmit(for seconds: Double) -> Bool {
            model.startTransmit()
            return Demo.wait(timeout: 8) { model.txPhase == .transmitting && model.txElapsed >= seconds }
        }

        // 1. 發射中輸出裝置停住，沒有人按停止
        model.debugUseSimulatedOutput(sink: { sent.append($0) }, stallAfter: 1.2)
        _ = ptt.take()
        var began = Date()
        model.startTransmit()
        if Demo.wait(timeout: 8, until: { model.txPhase == .idle }) {
            let took = Date().timeIntervalSince(began)
            Demo.spin(0.3)   // PTT 的放開在背景佇列上做
            if ptt.take() != [true, false] { problems.append("輸出停住：PTT 不是「按下一次、放開一次」") }
            if model.notice != stallNotice { problems.append("輸出停住：底列的訊息是「\(model.notice ?? "無")」") }
            // 輸出取了 1.2 秒之後停住，再過 1 秒的時限才認定；加上開始前的準備
            if took < 2.0 || took > 4.5 { problems.append(String(format: "輸出停住：%.1f 秒後才停止，預期 2–4.5 秒", took)) }
            details.append(String(format: "輸出停住 %.1f 秒後自動停止並放開 PTT", max(0, took - 1.2)))
        } else {
            problems.append("輸出停住之後發射沒有自動停止（PTT 一直按著）")
            model.abortTransmit()
        }

        // 2. 已經按了停止、正在等這一張送完，輸出才停住
        model.debugUseSimulatedOutput(sink: { sent.append($0) }, stallAfter: 1.6)
        _ = ptt.take()
        if transmit(for: 0.5) {
            model.stopTransmit()
            began = Date()
            if model.txPhase != .stopping { problems.append("按停止之後不是「結束發射中」") }
            if Demo.wait(timeout: 8, until: { model.txPhase == .idle }) {
                Demo.spin(0.3)
                if ptt.take() != [true, false] { problems.append("結束發射中輸出停住：PTT 不是「按下一次、放開一次」") }
                if model.notice != stallNotice { problems.append("結束發射中輸出停住：底列的訊息是「\(model.notice ?? "無")」") }
                // 這一張要 2.72 秒才送完；輸出在 1.6 秒停住，所以是保險讓它結束的（約按停止後 2.1 秒），不是正常送完
                let took = Date().timeIntervalSince(began)
                if took > 3.5 { problems.append(String(format: "結束發射中輸出停住：按停止後 %.1f 秒才結束", took)) }
            } else {
                problems.append("結束發射中輸出停住之後一直沒有結束（PTT 一直按著）")
                model.abortTransmit()
            }
        } else {
            problems.append("第二次發射沒有開始")
            model.abortTransmit()
        }

        // 3. 「結束發射中」再按一次：立刻停止
        model.debugUseSimulatedOutput(sink: { sent.append($0) }, stallAfter: nil)
        _ = ptt.take()
        _ = sent.take()
        if transmit(for: 0.5) {
            model.toggleTransmit()   // 第一次：送完這一張就停
            if model.txPhase != .stopping { problems.append("按發射鈕停止之後不是「結束發射中」") }
            model.toggleTransmit()   // 馬上又按：當成連按，不算
            if model.txPhase != .stopping { problems.append("連按兩下就立刻停止了（最後一張會被切掉）") }
            Demo.spin(AppModel.abortGuardSeconds + 0.1)
            if model.txPhase != .stopping { problems.append("還沒再按一次，這一張就結束了（測試的時間算錯了）") }
            model.toggleTransmit()   // 隔了半秒再按：立刻停止
            if model.txPhase != .idle { problems.append("「結束發射中」再按一次沒有立刻停止") }
            Demo.spin(0.3)
            if ptt.take() != [true, false] { problems.append("立刻停止：PTT 不是「按下一次、放開一次」") }
            if model.pttWarning != nil { problems.append("立刻停止：不該有 PTT 的警告") }
            let complete = Demo.receive(sent.take() + Demo.silence(seconds: 0.5)).flatMap(\.frames).filter(\.decoded)
            if !complete.isEmpty { problems.append("立刻停止：最後一張居然是完整的（\(complete.count) 張解得出來），沒有真的馬上停") }
            details.append("「結束發射中」再按一次立刻停止（半秒內連按的不算）")
        } else {
            problems.append("第三次發射沒有開始")
            model.abortTransmit()
        }

        // 4. 之後照常發射、正常停止：送出的幀都解得回來（立刻停止沒有把發射機的狀態弄亂）
        _ = ptt.take()
        _ = sent.take()
        model.startTransmit()
        if Demo.wait(timeout: 10, until: { model.txFramesSent >= 1 }) {
            model.stopTransmit()
            if Demo.wait(timeout: 10, until: { model.txPhase == .idle }) {
                Demo.spin(0.3)
                if ptt.take() != [true, false] { problems.append("之後的發射：PTT 不是「按下一次、放開一次」") }
                if let notice = model.notice { problems.append("之後的發射：\(notice)") }
                let good = Demo.receive(sent.take() + Demo.silence(seconds: 0.5)).flatMap(\.frames).filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }
                if good.count != model.txFramesSent || good.isEmpty { problems.append("之後的發射：送出 \(model.txFramesSent) 張，解回來 \(good.count) 張") }
                details.append("之後照常發射，\(good.count) 張都解得回來")
            } else {
                problems.append("之後的發射：按停止後沒有結束")
                model.abortTransmit()
            }
        } else {
            problems.append("之後的發射：一張都沒送完")
            model.abortTransmit()
        }

        // 5. 電腦即將睡眠：和系統真的要睡眠時送的是同一個通知。處理完就要已經停了、PTT 已經放開了——
        //    這裡不轉動 run loop、也不等背景佇列，直接看結果
        _ = ptt.take()
        if transmit(for: 0.4) {
            ptt.releaseDelay = 0.3   // 放開要花 0.3 秒：沒有等它做完的話，下面看到的就只有「按下」
            NSWorkspace.shared.notificationCenter.post(name: NSWorkspace.willSleepNotification, object: NSWorkspace.shared)
            if model.txPhase != .idle { problems.append("電腦要睡眠時發射沒有停") }
            if ptt.take() != [true, false] { problems.append("電腦要睡眠時，通知處理完了 PTT 還沒放開") }
            ptt.releaseDelay = 0
            if model.notice != L("電腦進入睡眠，已停止發射並放開 PTT") { problems.append("電腦要睡眠時底列的訊息是「\(model.notice ?? "無")」") }
            details.append("電腦要睡眠時立刻停止，通知處理完 PTT 已經放開")
        } else {
            problems.append("第五次發射沒有開始")
            model.abortTransmit()
        }
        // 剛按下發射、還在準備第一張的時候要睡眠：直接取消，PTT 不會按下去
        model.startTransmit()
        NSWorkspace.shared.notificationCenter.post(name: NSWorkspace.willSleepNotification, object: NSWorkspace.shared)
        if model.txPhase != .idle { problems.append("準備第一張時電腦要睡眠：發射沒有取消") }
        Demo.spin(1.0)
        if ptt.take().last == true { problems.append("準備第一張時電腦要睡眠：之後 PTT 還是按下去了") }
        // 沒有在發射的時候：什麼都不做
        NSWorkspace.shared.notificationCenter.post(name: NSWorkspace.willSleepNotification, object: NSWorkspace.shared)
        if model.txPhase != .idle || !ptt.take().isEmpty { problems.append("沒有在發射時電腦要睡眠：不該動到 PTT") }

        // 6. PTT 的指令說不準有沒有放開：要跳出警告
        let failing = FailingPTT()
        settings.debugPTTDriver = { failing }
        func attempt(_ label: String, down: Error?, up: Error?, expectWarning: Bool) {
            failing.keyDownError = down
            failing.keyUpError = up
            model.pttWarning = nil
            _ = failing.take()
            model.startTransmit()
            if down == nil {
                // 按得下去：送一點點之後立刻停止，放開的時候出錯
                if Demo.wait(timeout: 8, until: { model.txPhase == .transmitting && model.txElapsed >= 0.3 }) { model.abortTransmit() }
            }
            guard Demo.wait(timeout: 8, until: { model.txPhase == .idle }) else {
                problems.append("\(label)：發射沒有結束")
                model.abortTransmit()
                return
            }
            Demo.spin(0.4)
            if failing.take() != [true, false] { problems.append("\(label)：PTT 不是「按下一次、放開一次」") }
            if (model.pttWarning != nil) != expectWarning { problems.append("\(label)：\(expectWarning ? "沒有跳出警告" : "不該跳出警告")") }
            if expectWarning, let warning = model.pttWarning, !warning.contains("測試用") { problems.append("\(label)：警告裡沒有寫原因") }
        }
        attempt("放開失敗", down: nil, up: PTTError(message: "測試用：放開失敗"), expectWarning: true)
        attempt("按下沒有得到確認", down: PTTError(message: "測試用：按下沒有確認", mayBeKeyed: true), up: nil, expectWarning: true)
        attempt("按下失敗、之後的放開也失敗", down: PTTError(message: "測試用：按下失敗"), up: PTTError(message: "測試用：放開失敗"), expectWarning: true)
        attempt("電台根本沒開起來", down: PTTError(message: "測試用：開不起來"), up: nil, expectWarning: false)
        model.pttWarning = nil
        details.append("PTT 的指令說不準有沒有放開時跳出警告，確定沒按著的不警告")

        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
    }

    // MARK: 極端情況

    /// 讀圖的閘門：關著的時候，去讀圖的那一條佇列就停在這裡不回來
    /// （模擬檔案在斷了線的網路磁碟、還沒下載回來的雲端資料夾上，讀檔卡在系統裡）。
    private final class ReadGate {
        private let condition = NSCondition()
        private var closed = false
        private var waiting = 0
        func close() {
            condition.lock()
            closed = true
            condition.unlock()
        }
        func open() {
            condition.lock()
            closed = false
            condition.broadcast()
            condition.unlock()
        }
        /// 有人卡在閘門前面了嗎
        var stuck: Bool {
            condition.lock()
            defer { condition.unlock() }
            return waiting > 0
        }
        func pass() {
            condition.lock()
            waiting += 1
            while closed { condition.wait() }
            waiting -= 1
            condition.unlock()
        }
    }

    /// 使用者手上會遇到的極端情況（解錄音檔）：選到的不是聲音檔（空的、亂數、具名管線、指到裝置的連結、斷掉的連結），
    /// 以及錄音檔一碰就回不來（在沒有回應的磁碟上）。app 不能跟著不動；按停止要當場結束；之後照常解碼、照常發射。
    private static func testExtremeRecordings(_ coffee: Data, _ rocket: Data) {
        let name = "極端情況：不是聲音的檔案當錄音檔、錄音檔讀不回來"
        let manager = FileManager.default
        let root = manager.temporaryDirectory.appendingPathComponent("nbtv-selftest-extreme-recordings-\(getpid())", isDirectory: true)
        try? manager.removeItem(at: root)
        let folder = root.appendingPathComponent("mixed", isDirectory: true)
        try? manager.createDirectory(at: folder, withIntermediateDirectories: true)
        defer { try? manager.removeItem(at: root) }

        // 一段短的錄音：模式 12（每張 1.04 秒）三張，前後各留一點只有雜訊的時間
        guard let mode = Modes.find(12) else { return report(name, false, "找不到模式 12") }
        let tx = CoreTransmitter()
        let images = [coffee, rocket].compactMap { Demo.enlarge($0, to: mode.pictureSize) }
        guard tx.setMode(12), images.count == 2 else { return report(name, false, "做不出測試用的錄音") }
        tx.setCallsign("N0CALL")
        var signal: [Float] = []
        for index in 0..<3 {
            guard let frame = tx.encode(rgb: images[index % 2]) else { return report(name, false, "做不出測試用的錄音") }
            signal += frame.samples
        }
        signal += tx.finish()
        var seed: UInt32 = 4242
        let audio = (Demo.silence(seconds: 1.3) + signal + Demo.silence(seconds: 1)).map { sample -> Float in
            seed = seed &* 1_664_525 &+ 1_013_904_223
            return sample + (Float(seed >> 8) / Float(1 << 24) - 0.5) * 0.01
        }
        var noise = Data(count: 300_000)
        for index in noise.indices {
            seed = seed &* 1_664_525 &+ 1_013_904_223
            noise[index] = UInt8(truncatingIfNeeded: seed >> 24)
        }
        let good = root.appendingPathComponent("good.wav")
        let stuck = root.appendingPathComponent("1 stuck.wav"), after = root.appendingPathComponent("2 after.wav")
        let clip = root.appendingPathComponent("clip.mp4")
        var bad: [String] = []
        do {
            try writeTestWAV(audio, to: good, rate: 48000, channels: 1, bits: 16)
            try manager.copyItem(at: good, to: stuck)
            try manager.copyItem(at: good, to: after)
            try manager.copyItem(at: good, to: folder.appendingPathComponent("3 good.wav"))
            try Data().write(to: folder.appendingPathComponent("1 empty.wav"))
            try noise.write(to: folder.appendingPathComponent("2 noise.wav"))
            try Data("這不是聲音\n".utf8).write(to: folder.appendingPathComponent("4 text.mp3"))
            bad = ["1 empty.wav", "2 noise.wav", "4 text.mp3"]
        } catch {
            return report(name, false, "寫不出測試用的檔案：\(error.localizedDescription)")
        }
        // 具名管線：系統開檔那一步會一直等另一頭有人寫。名字排在好的那一個前面：卡住的話後面的都解不到
        if mkfifo(folder.appendingPathComponent("0 pipe.wav").path, 0o600) == 0 { bad.insert("0 pipe.wav", at: 0) }
        // 指到裝置的連結、斷掉的連結
        if (try? manager.createSymbolicLink(atPath: folder.appendingPathComponent("5 zero.wav").path, withDestinationPath: "/dev/zero")) != nil { bad.append("5 zero.wav") }
        if (try? manager.createSymbolicLink(atPath: folder.appendingPathComponent("6 gone.wav").path,
                                            withDestinationPath: root.appendingPathComponent("nothing-here.wav").path)) != nil { bad.append("6 gone.wav") }
        guard let cg = NBTV.image(fromRGB: rocket), Demo.makeVideo(at: clip, from: cg, seconds: 4, fps: 10) else {
            return report(name, false, "示範影片做不出來")
        }
        // 一碰就回不來的錄音檔：內容是好的，開它的時候在閘門前等著
        let gate = ReadGate()
        RecordingReader.debugBeforeOpen = { url in if url.lastPathComponent == "1 stuck.wav" { gate.pass() } }
        defer {
            gate.open()
            RecordingReader.debugBeforeOpen = nil
        }

        setenv("NBTV_NO_DEVICES", "1", 1)   // 狀態物件啟動時不開輸入裝置與鏡頭
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.sourceKind = .video
        settings.loopVideo = true
        settings.txModeID = 12
        let ptt = RecordingPTT()
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let sent = SampleCollector()
        model.debugUseSimulatedOutput { sent.append($0) }
        model.start()
        var shutDown = false
        defer { if !shutDown { model.shutdown() } }
        var problems: [String] = [], details: [String] = []

        // 1. 資料夾裡混著不是聲音的東西：每一個都說讀不了，好的那一個照常解出來，app 不會停在哪一個上面
        do {
            let began = Date()
            model.decodeRecordings([folder])
            let total = model.recordingDecode?.total ?? 0
            if total != bad.count + 1 { problems.append("資料夾裡應該有 \(bad.count + 1) 個要解，實際是 \(total) 個") }
            if Demo.wait(timeout: 90, until: { !model.decodingRecording }) {
                let results = model.recordingDecode?.results ?? []
                for file in bad {
                    guard let result = results.first(where: { $0.name == file }) else {
                        problems.append("「\(file)」沒有結果")
                        continue
                    }
                    if result.error == nil || result.pictures != 0 { problems.append("「\(file)」應該說明讀不了") }
                }
                let pictures = results.first(where: { $0.name == "3 good.wav" })?.pictures ?? -1
                if pictures != 3 { problems.append("混在裡面的那個好的錄音應該解出 3 張，實際 \(pictures) 張") }
                details.append("\(bad.count) 種不是聲音的檔案（" + bad.map { String($0.dropFirst(2)) }.joined(separator: "、")
                               + "）都說讀不了，混在裡面的錄音照常解出 \(pictures) 張（一共 "
                               + String(format: "%.1f", Date().timeIntervalSince(began)) + " 秒）")
            } else {
                problems.append("資料夾裡混著不是聲音的檔案：90 秒還沒解完（停在「\(model.recordingDecode?.current ?? "無")」）")
                model.stopRecordingDecode()
                _ = Demo.wait(timeout: 30, until: { !model.decodingRecording })
            }
            model.dismissRecordingDecode()
        }

        // 2. 錄音檔一碰就回不來：開檔卡在背景。app 不能跟著卡住；這時候不能發射（還算在解）；
        //    按停止當場結束，排在後面的不解；之後別的錄音檔照常解；卡住的那一次後來才回來也不算數
        do {
            gate.close()
            let began = Date()
            model.decodeRecordings([stuck, after])
            Demo.spin(1.5)
            let spent = Date().timeIntervalSince(began)
            if spent > 3 { problems.append(String(format: "錄音檔讀不回來：主執行緒卡了 %.1f 秒", spent)) }
            if !gate.stuck { problems.append("測試沒有成立：開檔沒有停在閘門前") }
            if !model.decodingRecording || model.recordingDecode?.current != stuck.lastPathComponent {
                problems.append("錄音檔讀不回來：應該還停在開那個檔案")
            }
            model.notice = nil
            model.startTransmit()
            if model.txPhase != .idle || model.notice != L("正在解碼錄音檔，解完或按停止之後才能發射") {
                problems.append("錄音檔還在開的時候按下發射，應該說明不能發射（實際：\(model.notice ?? "沒有說明")）")
            }
            model.stopRecordingDecode()
            if model.decodingRecording { problems.append("錄音檔讀不回來：按了停止沒有當場結束") }
            if let decode = model.recordingDecode {
                if !decode.results.isEmpty || decode.stopped != L("按了停止") {
                    problems.append("錄音檔讀不回來時按停止：不應該有結果（實際 \(decode.results.count) 個），而且要說明是按了停止")
                }
            } else {
                problems.append("錄音檔讀不回來時按停止：沒有留下說明")
            }
            _ = Demo.wait(timeout: 5, until: { !model.decodingRecording })
            model.dismissRecordingDecode()
            // 卡住的那一個還卡著：別的錄音檔照常解
            model.decodeRecordings([good])
            let finished = Demo.wait(timeout: 60, until: { !model.decodingRecording })
            let pictures = model.recordingDecode?.results.first?.pictures ?? -1
            if !finished || pictures != 3 { problems.append("前一個錄音檔還卡著的時候，別的錄音檔應該照常解出 3 張（實際 \(pictures) 張\(finished ? "" : "，60 秒還沒解完")）") }
            if !finished {
                model.stopRecordingDecode()
                _ = Demo.wait(timeout: 30, until: { !model.decodingRecording })
            }
            let before = model.history.count
            gate.open()   // 卡住的那一次這時候才回來
            Demo.spin(1.0)
            if model.decodingRecording || model.recordingDecode?.results.count != 1 || model.history.count != before {
                problems.append("卡住的那一次後來才回來，卻又解了起來")
            } else if finished && pictures == 3 {
                details.append("錄音檔一碰就回不來：app 沒有跟著卡住，按停止當場結束，別的錄音檔照常解出 3 張，卡住的那一次後來才回來也不算數")
            }
            model.dismissRecordingDecode()
        }

        // 3. 之後照常發射
        do {
            _ = ptt.take()
            _ = sent.take()
            var opened: Bool?
            model.openVideo(clip) { opened = $0 }
            if Demo.wait(timeout: 10, until: { opened != nil }), opened == true, Demo.wait(timeout: 10, until: { model.canTransmit }) {
                model.startTransmit()
                if Demo.wait(timeout: 10, until: { model.txFramesSent >= 1 }) {
                    model.stopTransmit()
                    if !Demo.wait(timeout: 10, until: { model.txPhase == .idle }) {
                        problems.append("之後的發射：按停止後沒有結束")
                        model.abortTransmit()
                        _ = Demo.wait(timeout: 5) { model.txPhase == .idle }
                    }
                    Demo.spin(0.3)   // PTT 的放開在背景佇列上做
                    if ptt.take() != [true, false] { problems.append("之後的發射：PTT 不是「按下一次、放開一次」") }
                    let frames = Demo.receive(sent.take() + Demo.silence(seconds: 0.5)).flatMap(\.frames)
                    let decoded = frames.filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }.count
                    if decoded != frames.count || decoded == 0 {
                        problems.append("之後的發射：送出的 \(frames.count) 張裡解得回來的只有 \(decoded) 張")
                    } else {
                        details.append("之後照常發射（\(decoded) 張都解得回來）")
                    }
                } else {
                    problems.append("之後的發射沒有開始（\(model.notice ?? "沒有訊息")）")
                    if model.txPhase == .starting { model.stopTransmit() } else { model.abortTransmit() }
                    _ = Demo.wait(timeout: 5) { model.txPhase == .idle }
                }
            } else {
                problems.append("之後開影片開不起來")
            }
        }

        // 4. 還在開檔的時候結束 app：卡住的那一次後來回來，不會再去動已經收掉的東西
        do {
            gate.close()
            model.decodeRecordings([stuck])
            Demo.spin(0.5)
            if !gate.stuck { problems.append("測試沒有成立：結束之前開檔沒有停在閘門前") }
            model.shutdown()
            shutDown = true
            let before = model.history.count
            gate.open()
            Demo.spin(1.0)
            if model.history.count != before || (model.recordingDecode?.progress ?? 0) > 0 || !(model.recordingDecode?.results.isEmpty ?? true) {
                problems.append("app 結束之後，卡住的那一次回來卻又解了起來")
            } else {
                details.append("還在開檔時結束 app：晚回來的那一次沒有再動")
            }
        }

        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
    }

    /// 使用者手上會遇到的極端情況（來源是圖片序列）：發射中圖片檔被刪掉、讀圖卡在系統裡回不來。
    /// 每一種之後 PTT 都要放開，app 還能照常發射。
    private static func testExtremeImages(_ pictures: [Data]) {
        let name = "極端情況：發射中圖片檔被刪掉、讀圖卡住回不來"
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-extreme-\(getpid())", isDirectory: true)
        try? FileManager.default.removeItem(at: root)
        defer { try? FileManager.default.removeItem(at: root) }
        /// 做一個放了 count 張圖片的資料夾
        func makeFolder(_ label: String, count: Int) -> URL? {
            let folder = root.appendingPathComponent(label, isDirectory: true)
            try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
            for index in 0..<count {
                guard let image = NBTV.image(fromRGB: pictures[index % pictures.count]),
                      Demo.writeImage(image, to: folder.appendingPathComponent("p\(index + 1).png"), scale: 4) else { return nil }
            }
            return folder
        }

        setenv("NBTV_NO_DEVICES", "1", 1)   // 狀態物件啟動時不開輸入裝置與鏡頭
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.sourceKind = .images
        settings.loopImages = true   // 不會自己送完，要按停止
        settings.txModeID = 12       // 模式 12：每張 1.04 秒
        let ptt = RecordingPTT()
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let sent = SampleCollector()
        model.debugUseSimulatedOutput { sent.append($0) }
        let gate = ReadGate()
        ImageSequenceSource.debugBeforeLoad = { _ in gate.pass() }
        let normalDeadAir = AppModel.deadAirSeconds
        model.start()
        defer {
            gate.open()   // 先放行，卡著的那一條佇列才回得來
            ImageSequenceSource.debugBeforeLoad = nil
            AppModel.deadAirSeconds = normalDeadAir
            model.shutdown()
        }
        var problems: [String] = [], details: [String] = []
        let deadAirNotice = L("來源一直沒有給下一張畫面，已停止發射並放開 PTT")

        /// 換一批圖片，等到預覽出來
        func choose(_ folder: URL?, count: Int) -> Bool {
            guard let folder, model.openImages([folder]) == count else { return false }
            return Demo.wait(timeout: 10) { model.canTransmit && model.sourcePreview != nil }
        }
        /// 這一次發射沒有照預期結束：硬把它停下來，後面的項目才測得下去
        func forceStop() {
            if model.txPhase == .starting { model.stopTransmit() } else { model.abortTransmit() }
            _ = Demo.wait(timeout: 5) { model.txPhase == .idle }
            Demo.spin(0.3)
            _ = ptt.take()
        }
        /// 這一次送出去的音訊解回來：完整的幾張、總共幾張
        func decodedFrames() -> (good: Int, all: Int) {
            let frames = Demo.receive(sent.take() + Demo.silence(seconds: 0.5)).flatMap(\.frames)
            return (frames.filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }.count, frames.count)
        }

        // 1. 發射中把圖片檔全部刪掉（循環播放開著）：讀不到的從序列裡拿掉，已經讀進來的幾張繼續輪流送；按停止照常結束
        if choose(makeFolder("deleted", count: 6), count: 6) {
            _ = ptt.take()
            _ = sent.take()
            model.startTransmit()
            if Demo.wait(timeout: 10, until: { model.txFramesSent >= 1 }) {
                let files = model.imageFiles
                for file in files { try? FileManager.default.removeItem(at: file) }
                let before = model.txFramesSent
                // 再送幾張：這段時間裡輪到的檔案都已經不在了
                let moved = Demo.wait(timeout: 12) { model.txFramesSent >= before + 4 || model.txPhase == .idle }
                let left = model.imageFiles.count
                if !moved { problems.append("圖片檔被刪掉之後發射停在那裡不動（送了 \(model.txFramesSent) 張）") }
                if left >= files.count { problems.append("圖片檔被刪掉之後，讀不到的沒有從序列裡拿掉") }
                let endedByItself = model.txPhase == .idle
                if !endedByItself { model.stopTransmit() }
                if Demo.wait(timeout: 10, until: { model.txPhase == .idle }) {
                    Demo.spin(0.3)   // PTT 的放開在背景佇列上做
                    if ptt.take() != [true, false] { problems.append("圖片檔被刪掉：PTT 不是「按下一次、放開一次」") }
                    let (good, all) = decodedFrames()
                    if good != all || good == 0 { problems.append("圖片檔被刪掉：送出的 \(all) 張裡解得回來的只有 \(good) 張") }
                    details.append("發射中刪掉 \(files.count) 個圖片檔：讀不到的 \(files.count - left) 張從序列拿掉，"
                        + (endedByItself ? "沒有圖可送就自己收尾" : "已經讀進來的 \(left) 張繼續輪流送、按停止正常結束") + "（\(good) 張都解得回來）")
                } else {
                    problems.append("圖片檔被刪掉之後按停止，發射沒有結束")
                    forceStop()
                }
            } else {
                problems.append("第一次發射沒有開始")
                forceStop()
            }
        } else {
            problems.append("第一批測試用的圖片做不出來，或一直沒有預覽")
        }

        // 2. 發射中讀圖卡住回不來，沒有人按停止：手上的送完之後電台空著發射，過了時限自己停止、放開 PTT
        AppModel.deadAirSeconds = 1.5   // 測試時不必真的等十秒
        if choose(makeFolder("stuck", count: 8), count: 8) {
            _ = ptt.take()
            model.startTransmit()
            if Demo.wait(timeout: 10, until: { model.txPhase == .transmitting }) {
                gate.close()
                let began = Date()
                if Demo.wait(timeout: 20, until: { model.txPhase == .idle }) {
                    let took = Date().timeIntervalSince(began)
                    Demo.spin(0.3)
                    if ptt.take() != [true, false] { problems.append("讀圖卡住：PTT 不是「按下一次、放開一次」") }
                    if model.notice != deadAirNotice { problems.append("讀圖卡住：底列的訊息是「\(model.notice ?? "無")」") }
                    if !gate.stuck { problems.append("讀圖卡住：其實沒有哪一次讀圖卡在閘門上（這一段沒有測到東西）") }
                    details.append(String(format: "發射中讀圖卡住：%.1f 秒後自己停止並放開 PTT（空著發射的時限設成 1.5 秒）", took))
                } else {
                    problems.append("讀圖卡住之後發射沒有自己停止（PTT 一直按著，電台空著發射）")
                    forceStop()
                }
            } else {
                problems.append("第二次發射沒有開始")
                forceStop()
            }
            gate.open()
            Demo.spin(0.5)   // 卡著的那一次讀圖回來（它的結果已經沒有人要了）
        } else {
            problems.append("第二批測試用的圖片做不出來，或一直沒有預覽")
        }

        // 3. 讀圖卡住、電台已經空著發射的時候按一次停止：要結束得了（不必再按一次「立刻停止」）
        AppModel.deadAirSeconds = 60   // 這一段看的是「按停止」，不讓它自己先停
        if choose(makeFolder("stop", count: 8), count: 8) {
            _ = ptt.take()
            model.startTransmit()
            if Demo.wait(timeout: 10, until: { model.txPhase == .transmitting }) {
                gate.close()
                _ = Demo.wait(timeout: 10) { gate.stuck }
                Demo.spin(3.5)   // 手上的（最多兩張）都送完，下一張一直沒有回來
                if model.txPhase != .transmitting { problems.append("讀圖卡住、還沒按停止，就已經不是「發射中」了") }
                let began = Date()
                model.stopTransmit()
                if Demo.wait(timeout: 8, until: { model.txPhase == .idle }) {
                    let took = Date().timeIntervalSince(began)
                    Demo.spin(0.3)
                    if ptt.take() != [true, false] { problems.append("讀圖卡住時按停止：PTT 不是「按下一次、放開一次」") }
                    details.append(String(format: "讀圖卡住時按一次停止：%.1f 秒後結束並放開 PTT", took))
                } else {
                    problems.append("讀圖卡住時按一次停止，一直停在「結束發射中」（PTT 一直按著）")
                    forceStop()
                }
            } else {
                problems.append("第三次發射沒有開始")
                forceStop()
            }
            gate.open()
            Demo.spin(0.5)
        } else {
            problems.append("第三批測試用的圖片做不出來，或一直沒有預覽")
        }

        // 4. 讀圖卡住的時候按發射：停在「準備中」，PTT 不會按下去，再按一次就取消。讀圖恢復之後照常發射
        AppModel.deadAirSeconds = normalDeadAir
        if choose(makeFolder("start", count: 8), count: 8) {
            _ = ptt.take()
            _ = sent.take()
            gate.close()
            model.selectImage(5)   // 還沒讀過的一張：預覽要去讀它，就卡在那裡
            if !Demo.wait(timeout: 5, until: { gate.stuck }) { problems.append("選了還沒讀過的圖片，卻沒有哪一次讀圖卡在閘門上") }
            model.startTransmit()
            Demo.spin(1.5)
            if model.txPhase != .starting { problems.append("讀圖卡住時按發射：不是停在「準備中」（是 \(model.txPhase)）") }
            if !ptt.take().isEmpty { problems.append("讀圖卡住時按發射：第一張還沒有準備好，PTT 就動了") }
            model.toggleTransmit()
            if model.txPhase != .idle { problems.append("「準備中」再按一次沒有取消") }
            gate.open()
            Demo.spin(0.8)
            if ptt.take().contains(true) { problems.append("取消之後讀圖才回來：PTT 還是按下去了") }
            model.startTransmit()
            if Demo.wait(timeout: 10, until: { model.txFramesSent >= 2 }) {
                model.stopTransmit()
                if Demo.wait(timeout: 10, until: { model.txPhase == .idle }) {
                    Demo.spin(0.3)
                    if ptt.take() != [true, false] { problems.append("讀圖恢復之後的發射：PTT 不是「按下一次、放開一次」") }
                    let (good, all) = decodedFrames()
                    if good != all || good < 2 { problems.append("讀圖恢復之後的發射：送出的 \(all) 張裡解得回來的只有 \(good) 張") }
                    details.append("讀圖卡住時按發射：停在「準備中」、PTT 沒有按下，再按一次就取消；恢復之後照常發射（\(good) 張都解得回來）")
                } else {
                    problems.append("讀圖恢復之後的發射：按停止後沒有結束")
                    forceStop()
                }
            } else {
                problems.append("讀圖恢復之後發射不了")
                forceStop()
            }
        } else {
            problems.append("第四批測試用的圖片做不出來，或一直沒有預覽")
        }

        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
    }

    /// 使用者手上會遇到的極端情況（來源是影片檔）：選到不是影片的東西、發射中亂拖位置亂按播放、發射中換來源、
    /// 發射中影片檔被截斷又刪掉。每一種之後 PTT 都要放開，app 還能照常發射。
    private static func testExtremeVideo(_ image: Data) {
        let name = "極端情況：不是影片的檔案、發射中亂拖影片、發射中影片檔壞掉"
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-extreme-video-\(getpid())", isDirectory: true)
        try? FileManager.default.removeItem(at: root)
        try? FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: root) }
        let good = root.appendingPathComponent("clip.mp4"), victim = root.appendingPathComponent("victim.mp4")
        guard let cg = NBTV.image(fromRGB: image), Demo.makeVideo(at: good, from: cg, seconds: 4, fps: 10),
              (try? FileManager.default.copyItem(at: good, to: victim)) != nil else {
            report(name, false, "示範影片做不出來")
            return
        }
        // 各種不是影片的東西，副檔名都取成影片的
        var bad: [(label: String, url: URL)] = []
        func file(_ label: String, _ fileName: String, _ data: Data) {
            let url = root.appendingPathComponent(fileName)
            if (try? data.write(to: url)) != nil { bad.append((label, url)) }
        }
        var state: UInt32 = 20261204
        var noise = Data(count: 300_000)
        for index in noise.indices {
            state = state &* 1_664_525 &+ 1_013_904_223
            noise[index] = UInt8(truncatingIfNeeded: state >> 24)
        }
        file("空的檔案", "empty.mp4", Data())
        file("亂數", "noise.mp4", noise)
        file("文字檔", "text.mov", Data("這不是影片\n".utf8))
        if let whole = try? Data(contentsOf: good) { file("只有開頭的影片", "head.mp4", Data(whole.prefix(2000))) }
        let directory = root.appendingPathComponent("folder.mp4", isDirectory: true)
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        bad.append(("資料夾", directory))
        bad.append(("不存在的檔案", root.appendingPathComponent("missing.mp4")))
        // 具名管線：一打開就等在那裡的東西。交給 AVFoundation 的話它會一直等，還可能連帶讓之後的影片都開不起來，
        // 所以 app 要在那之前就說開不了（VideoFileSource.open 的試讀）
        let pipe = root.appendingPathComponent("pipe.mp4")
        if mkfifo(pipe.path, 0o600) == 0 { bad.append(("具名管線", pipe)) }
        // 一碰就回不來的檔案（在沒有回應的磁碟上）：內容是好的影片，試讀它的時候在閘門前等著
        let stuck = root.appendingPathComponent("stuck.mp4")
        try? FileManager.default.copyItem(at: good, to: stuck)
        let gate = ReadGate()
        VideoFileSource.debugBeforeProbe = { url in if url.lastPathComponent == "stuck.mp4" { gate.pass() } }
        defer {
            gate.open()
            VideoFileSource.debugBeforeProbe = nil
        }

        setenv("NBTV_NO_DEVICES", "1", 1)   // 狀態物件啟動時不開輸入裝置與鏡頭
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.sourceKind = .video
        settings.loopVideo = true    // 不會自己播完，要按停止
        settings.txModeID = 12       // 模式 12：每張 1.04 秒
        let ptt = RecordingPTT()
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let sent = SampleCollector()
        model.debugUseSimulatedOutput { sent.append($0) }
        model.start()
        defer { model.shutdown() }
        var problems: [String] = [], details: [String] = []

        func forceStop() {
            if model.txPhase == .starting { model.stopTransmit() } else { model.abortTransmit() }
            _ = Demo.wait(timeout: 5) { model.txPhase == .idle }
            Demo.spin(0.3)
            _ = ptt.take()
        }
        func decodedFrames() -> (good: Int, all: Int) {
            let frames = Demo.receive(sent.take() + Demo.silence(seconds: 0.5)).flatMap(\.frames)
            return (frames.filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }.count, frames.count)
        }
        /// 開一個好的影片，等到有來源畫面
        func openGood(_ url: URL) -> Bool {
            var opened: Bool?
            model.openVideo(url) { opened = $0 }
            return Demo.wait(timeout: 10, until: { opened != nil }) && opened == true && Demo.wait(timeout: 10, until: { model.canTransmit })
        }
        /// 按停止，等它結束；看 PTT 與送出去的幀
        func stopAndCheck(_ label: String) -> Int? {
            if model.txPhase != .idle { model.stopTransmit() }
            guard Demo.wait(timeout: 10, until: { model.txPhase == .idle }) else {
                problems.append("\(label)：按停止後沒有結束")
                forceStop()
                return nil
            }
            Demo.spin(0.3)   // PTT 的放開在背景佇列上做
            if ptt.take() != [true, false] { problems.append("\(label)：PTT 不是「按下一次、放開一次」") }
            let (good, all) = decodedFrames()
            if good != all || good == 0 { problems.append("\(label)：送出的 \(all) 張裡解得回來的只有 \(good) 張") }
            return good
        }

        // 1. 不是影片的東西當影片開：說開不了；硬按發射也沒有畫面可以送，PTT 不會按下去
        var refused = 0
        for (label, url) in bad {
            var opened: Bool?
            model.openVideo(url) { opened = $0 }
            guard Demo.wait(timeout: 8, until: { opened != nil }) else {
                problems.append("\(label)：開了之後一直沒有回應")
                continue
            }
            if opened == true { problems.append("\(label)：居然開得起來") }
            if model.sourceMessage != L("無法播放這個影片檔") { problems.append("\(label)：預覽那一格的訊息是「\(model.sourceMessage ?? "無")」") }
            model.startTransmit()
            if !Demo.wait(timeout: 5, until: { model.txPhase == .idle }) {
                problems.append("\(label)：硬按發射之後沒有回到待命")
                forceStop()
            }
            Demo.spin(0.2)
            if ptt.take().contains(true) { problems.append("\(label)：沒有畫面可以送，PTT 還是按下去了") }
            if opened == false { refused += 1 }
        }
        details.append("\(refused)／\(bad.count) 種不是影片的檔案都說開不了，硬按發射也不會按下 PTT")

        // 2. 影片檔一碰就回不來：試讀卡在背景，不會有回應。app 不能跟著卡住、硬按發射不會按下 PTT；
        //    換一個影片照樣開得起來；卡住的那一次後來才回來的話不算數（不會把現在開著的影片換掉）
        do {
            gate.close()
            var opened: Bool?
            let began = Date()
            model.openVideo(stuck) { opened = $0 }
            Demo.spin(1.5)
            let spent = Date().timeIntervalSince(began)
            if spent > 3 { problems.append(String(format: "影片檔讀不回來：主執行緒卡了 %.1f 秒", spent)) }
            if !gate.stuck { problems.append("測試沒有成立：試讀沒有停在閘門前") }
            if opened != nil { problems.append("影片檔讀不回來：試讀還卡著，卻已經回報開檔的結果") }
            model.startTransmit()
            if !Demo.wait(timeout: 5, until: { model.txPhase == .idle }) {
                problems.append("影片檔讀不回來：硬按發射之後沒有回到待命")
                forceStop()
            }
            Demo.spin(0.2)
            if ptt.take().contains(true) { problems.append("影片檔讀不回來：沒有畫面可以送，PTT 還是按下去了") }
            if openGood(good) {
                gate.open()   // 卡住的那一次這時候才回來
                Demo.spin(0.5)
                if opened != nil || model.videoName != good.lastPathComponent || !model.canTransmit {
                    problems.append("卡住的那一次後來才回來，卻把現在開著的影片換掉了（開著的是「\(model.videoName ?? "無")」）")
                } else {
                    details.append("影片檔一碰就回不來：app 沒有跟著卡住，換一個影片照樣開得起來，卡住的那一次後來才回來也不算數")
                }
            } else {
                problems.append("影片檔讀不回來的時候，別的影片開不起來")
                gate.open()
            }
        }

        // 3. 發射中亂拖影片的位置、亂按播放與暫停、換到別的來源又換回來
        if openGood(good) {
            _ = ptt.take()
            _ = sent.take()
            model.startTransmit()
            if Demo.wait(timeout: 10, until: { model.txPhase == .transmitting }) {
                let length = max(model.videoDuration, 1)
                var moves = 0
                for step in 0..<80 {
                    state = state &* 1_664_525 &+ 1_013_904_223
                    let pick = Int(state >> 16) % 100, fraction = Double(state >> 8 & 0xFFFF) / 65535
                    if pick < 55 {
                        // 範圍外的位置也給（負的、超過結尾的）
                        model.scrubVideo(to: fraction * (length + 2) - 1, editing: pick % 2 == 0)
                    } else if pick < 85 {
                        model.toggleVideoPlayback()
                    } else if pick < 93 {
                        model.setSourceKind(.camera)   // 沒有開鏡頭：沒有新的畫面，重送上一格
                    } else {
                        model.setSourceKind(.video)
                    }
                    moves += 1
                    Demo.spin(step % 7 == 0 ? 0.12 : 0.03)
                    if model.txPhase != .transmitting { break }
                }
                model.setSourceKind(.video)
                model.scrubVideo(to: 0.5, editing: false)
                if model.txPhase != .transmitting { problems.append("亂拖影片的時候發射自己停了（\(model.notice ?? "沒有訊息")）") }
                if let good = stopAndCheck("發射中亂拖影片") {
                    details.append("發射中亂拖位置、亂按播放與暫停、換來源 \(moves) 次：照常送（\(good) 張都解得回來），按停止正常結束")
                }
            } else {
                problems.append("亂拖影片的那一次發射沒有開始")
                forceStop()
            }
        } else {
            problems.append("好的影片開不起來，或一直沒有來源畫面")
        }

        // 4. 發射中影片檔被截斷、再被刪掉：播不下去就重送最後那一格，不會當掉；按停止照常結束，之後開別的影片照常發射
        if openGood(victim) {
            _ = ptt.take()
            _ = sent.take()
            model.startTransmit()
            if Demo.wait(timeout: 10, until: { model.txFramesSent >= 1 }) {
                if let handle = try? FileHandle(forWritingTo: victim) {
                    try? handle.truncate(atOffset: 3000)
                    try? handle.close()
                }
                Demo.spin(1.0)
                try? FileManager.default.removeItem(at: victim)
                let before = model.txFramesSent
                let moved = Demo.wait(timeout: 12) { model.txFramesSent >= before + 3 || model.txPhase == .idle }
                if !moved { problems.append("影片檔壞掉之後發射停在那裡不動") }
                let endedByItself = model.txPhase == .idle
                if let good = stopAndCheck("發射中影片檔壞掉") {
                    details.append("發射中影片檔被截斷又刪掉：" + (endedByItself ? "發射自己停了（\(model.notice ?? "沒有訊息")）" : "繼續送（重送最後那一格），按停止正常結束") + "，\(good) 張都解得回來")
                }
            } else {
                problems.append("影片檔壞掉的那一次發射沒有開始")
                forceStop()
            }
            // 之後開別的影片照常發射
            if openGood(good) {
                _ = ptt.take()
                _ = sent.take()
                model.startTransmit()
                if Demo.wait(timeout: 10, until: { model.txFramesSent >= 1 }) {
                    if stopAndCheck("之後的發射") != nil { details.append("之後換一個影片照常發射") }
                } else {
                    problems.append("影片檔壞掉之後，換一個影片也發射不了")
                    forceStop()
                }
            } else {
                problems.append("影片檔壞掉之後，別的影片開不起來")
            }
        } else {
            problems.append("第二個影片開不起來，或一直沒有來源畫面")
        }

        report(name, problems.isEmpty, problems.isEmpty ? details.joined(separator: "；") : problems.joined(separator: "；"))
    }

    // MARK: 定時發射

    /// 定時發射的時刻怎麼算：對齊整點的固定間隔。
    private static func testScheduleTimes() {
        let name = "定時發射：下一次的時刻"
        var problems: [String] = []
        func calendar(_ zone: String) -> Calendar {
            var calendar = Calendar(identifier: .gregorian)
            calendar.timeZone = TimeZone(identifier: zone) ?? .current
            return calendar
        }
        func at(_ calendar: Calendar, _ month: Int, _ day: Int, _ hour: Int, _ minute: Int, _ second: Double = 0) -> Date {
            let whole = calendar.date(from: DateComponents(year: 2026, month: month, day: day, hour: hour, minute: minute)) ?? Date()
            return whole.addingTimeInterval(second)
        }
        let taipei = calendar("Asia/Taipei")
        let cases: [(from: Date, interval: Int, expected: Date)] = [
            (at(taipei, 11, 24, 12, 0), 15, at(taipei, 11, 24, 12, 15)),          // 剛好在時刻上：算下一個
            (at(taipei, 11, 24, 12, 14, 59.9), 15, at(taipei, 11, 24, 12, 15)),
            (at(taipei, 11, 24, 12, 15, 0.1), 15, at(taipei, 11, 24, 12, 30)),
            (at(taipei, 11, 24, 12, 59, 30), 15, at(taipei, 11, 24, 13, 0)),
            (at(taipei, 11, 24, 23, 50), 20, at(taipei, 11, 25, 0, 0)),           // 跨過午夜
            (at(taipei, 11, 24, 12, 7, 3), 5, at(taipei, 11, 24, 12, 10)),
            (at(taipei, 11, 24, 12, 7, 3), 10, at(taipei, 11, 24, 12, 10)),
            (at(taipei, 11, 24, 12, 7, 3), 20, at(taipei, 11, 24, 12, 20)),
            (at(taipei, 11, 24, 12, 7, 3), 30, at(taipei, 11, 24, 12, 30)),
            (at(taipei, 11, 24, 12, 7, 3), 60, at(taipei, 11, 24, 13, 0)),
        ]
        for item in cases {
            let got = TransmitSchedule.nextFire(after: item.from, intervalMinutes: item.interval, calendar: taipei)
            if abs(got.timeIntervalSince(item.expected)) > 0.001 {
                problems.append("每 \(item.interval) 分鐘：算出 \(TransmitSchedule.clockText(got, calendar: taipei))，應該是 \(TransmitSchedule.clockText(item.expected, calendar: taipei))")
            }
        }
        // 時區和世界協調時間差的不是整點的地方（印度是 +5:30）：照當地的時鐘對齊
        let kolkata = calendar("Asia/Kolkata")
        let india = TransmitSchedule.nextFire(after: at(kolkata, 11, 24, 12, 7), intervalMinutes: 15, calendar: kolkata)
        if TransmitSchedule.clockText(india, calendar: kolkata) != "12:15" {
            problems.append("印度的時區算出 \(TransmitSchedule.clockText(india, calendar: kolkata))，應該是 12:15")
        }
        // 連續走 30 小時，跨過日光節約時間結束的那一夜（紐約，2026-11-01 凌晨 2 點撥回 1 點）：
        // 每一個時刻都剛好比前一個晚一個間隔，當地時鐘上的分是間隔的倍數、秒是 0
        let newYork = calendar("America/New_York")
        var walked = 0
        for interval in TransmitSchedule.intervals {
            var time = at(newYork, 10, 31, 20, 3)
            let end = time.addingTimeInterval(30 * 3600)
            var previous: Date?
            var bad = 0
            while time < end {
                let next = TransmitSchedule.nextFire(after: time, intervalMinutes: interval, calendar: newYork)
                let parts = newYork.dateComponents([.minute, .second], from: next)
                let whole = abs(next.timeIntervalSinceReferenceDate - next.timeIntervalSinceReferenceDate.rounded()) < 1e-6
                if next <= time || (parts.minute ?? 1) % interval != 0 || parts.second != 0 || !whole { bad += 1 }
                if let previous, abs(next.timeIntervalSince(previous) - Double(interval * 60)) > 0.001 { bad += 1 }
                previous = next
                time = next
                walked += 1
            }
            if bad > 0 { problems.append("每 \(interval) 分鐘、跨過日光節約時間結束的那一夜：有 \(bad) 個時刻不對") }
        }
        if TransmitSchedule.minutesText(15) != "00、15、30、45" || TransmitSchedule.minutesText(5) != "00、05、10 … 55"
            || TransmitSchedule.minutesText(60) != "00" {
            problems.append("列出一小時裡哪幾分的文字不對：\(TransmitSchedule.minutesText(15))／\(TransmitSchedule.minutesText(5))／\(TransmitSchedule.minutesText(60))")
        }
        report(name, problems.isEmpty, problems.isEmpty
               ? "\(cases.count) 個例子、印度的時區、紐約跨過日光節約時間結束的 30 小時（\(walked) 個時刻）都對"
               : problems.joined(separator: "；"))
    }

    /// 這個行程現在有沒有向系統宣告「不要因為閒置而睡眠」（查不到時回傳 nil）。
    private static func holdsIdleSleepAssertion() -> Bool? {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/pmset")
        process.arguments = ["-g", "assertions"]
        let pipe = Pipe()
        process.standardOutput = pipe
        process.standardError = Pipe()
        guard (try? process.run()) != nil else { return nil }
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        guard process.terminationStatus == 0, let text = String(data: data, encoding: .utf8) else { return nil }
        let mine = "pid \(getpid())("
        return text.split(separator: "\n").contains { $0.contains(mine) && $0.contains("PreventUserIdleSystemSleep") }
    }

    /// 定時發射的整個流程。和影片來源那一項一樣，用的是 app 真正的狀態物件、模擬的音訊輸出與記錄用的 PTT，
    /// 另外把時鐘換成假的（從某個時刻的前一秒開始，照實際經過的時間往前走），不必真的等到整點：
    ///   * 還沒選影片、沒有呼號時到了時間不發射，原因記下來
    ///   * 到了時間自動開始：來源是鏡頭就先換成影片檔，影片從頭播（不是從原來停的地方），
    ///     勾了循環播放也只播一次，播完自動停止、放開 PTT，來源換回鏡頭；送出去的每一張都解得回來
    ///   * 到了時間正在發射、或正在收別人的畫面：那一次跳過（後者可以關掉）
    ///   * 錯過了時間（時鐘一下子跳過去，就像電腦剛睡醒）不補發；時鐘被往回調、間隔改了，下一次的時刻跟著重算
    ///   * 影片一直沒有播完（中途被換成別的來源）：超過上限自動停止
    ///   * 開著的時候向系統宣告不要因為閒置而睡眠，關掉就收回
    ///   * 上次選的影片檔，啟動時自動開啟
    private static func testScheduledTransmit(_ image: Data) {
        let name = "定時發射：到了時間自動發射影片，播完自動停止"
        let seconds = 3
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("nbtv-selftest-schedule-\(getpid()).mp4")
        defer { try? FileManager.default.removeItem(at: url) }
        guard let cg = NBTV.image(fromRGB: image), Demo.makeVideo(at: url, from: cg, seconds: seconds, fps: 10) else {
            report(name, false, "示範影片做不出來")
            return
        }
        // 影片開頭與結尾那一格縮成 96×72 的樣子，之後拿來認收到的畫面
        let reference = VideoFileSource()
        defer { reference.close() }
        var referenceOpened: Bool?
        reference.open(url) { referenceOpened = $0 }
        guard Demo.wait(timeout: 10, until: { referenceOpened != nil }), referenceOpened == true else {
            report(name, false, "影片無法開啟")
            return
        }
        func picture(at time: Double) -> Data? {
            var arrived = false
            reference.player.seek(to: CMTime(seconds: time, preferredTimescale: 600), toleranceBefore: .zero, toleranceAfter: .zero) { _ in
                DispatchQueue.main.async { arrived = true }
            }
            guard Demo.wait(timeout: 5, until: { arrived }) else { return nil }
            var rgb: Data?
            _ = Demo.wait(timeout: 5) {
                if let buffer = reference.copyCurrentFrame() { rgb = FrameScaler.scale(buffer, mode: .fill)?.rgb }
                return rgb != nil
            }
            return rgb
        }
        guard let first = picture(at: 0), let last = picture(at: Double(seconds)), difference(first, last) > 12 else {
            report(name, false, "取不到影片開頭與結尾的畫面，或兩者太像")
            return
        }

        setenv("NBTV_NO_DEVICES", "1", 1)   // 不開輸入裝置，也不開鏡頭
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.sourceKind = .video
        settings.loopVideo = true    // 定時發射不管這個，照樣只播一次
        settings.txModeID = 12       // 模式 12：每張 1.04 秒
        let ptt = RecordingPTT()
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        let sent = SampleCollector()
        model.debugUseSimulatedOutput { sent.append($0) }
        let margin = AppModel.scheduleMarginSeconds
        AppModel.scheduleMarginSeconds = 1   // 「超過上限自動停止」那一段不必等那麼久
        model.start()
        defer {
            model.shutdown()
            AppModel.scheduleMarginSeconds = margin
        }

        // 假的時鐘：從 setClock 給的時刻開始，照實際經過的時間往前走
        let calendar = Calendar.current
        func moment(_ hour: Int, _ minute: Int, _ second: Double = 0) -> Date {
            (calendar.date(bySettingHour: hour, minute: minute, second: 0, of: Date()) ?? Date()).addingTimeInterval(second)
        }
        var base = Date(), began = Date()
        func setClock(_ hour: Int, _ minute: Int, _ second: Double) {
            base = moment(hour, minute, second)
            began = Date()
        }
        model.clock = { base.addingTimeInterval(Date().timeIntervalSince(began)) }
        /// 關掉、把時鐘撥到某個時刻、再打開：下一次的時刻從新的時間算起
        func rearm(_ hour: Int, _ minute: Int, _ second: Double) {
            model.setScheduleArmed(false)
            setClock(hour, minute, second)
            model.setScheduleArmed(true)
        }
        func next() -> String { model.scheduleNextFire.map { TransmitSchedule.clockText($0) } ?? "沒有" }
        /// 等到「上一次」的結果是某個時刻的
        func waitForEvent(_ label: String, timeout: Double = 4) -> String? {
            _ = Demo.wait(timeout: timeout) { model.scheduleLastEvent?.hasPrefix(label) == true }
            return model.scheduleLastEvent?.hasPrefix(label) == true ? model.scheduleLastEvent : nil
        }
        var problems: [String] = []
        var details: [String] = []

        // 1. 還沒選影片：打開之後到了時間不發射。打開的時候順便看睡眠的宣告
        rearm(12, 14, 59.2)
        if next() != "12:15" { problems.append("12:14:59 打開，下一次是 \(next())，應該是 12:15") }
        if !model.scheduleSummary.contains("還沒選擇影片檔") { problems.append("還沒選影片時頂列寫的是「\(model.scheduleSummary)」") }
        let heldWhileOn = holdsIdleSleepAssertion()
        if let event = waitForEvent("12:15") {
            if !event.contains("還沒選擇影片檔") { problems.append("還沒選影片：記下來的是「\(event)」") }
        } else {
            problems.append("還沒選影片：到了時間沒有記下任何結果")
        }
        if model.txPhase != .idle || !ptt.take().isEmpty { problems.append("還沒選影片卻開始發射了") }
        if next() != "12:30" { problems.append("12:15 過了之後下一次是 \(next())，應該是 12:30") }

        // 2. 開影片（循環播放，所以一開就播），再把來源換成鏡頭（沒有鏡頭可開，不影響）；影片停在快到結尾的地方
        var opened: Bool?
        model.openVideo(url) { opened = $0 }
        guard Demo.wait(timeout: 10, until: { opened != nil }), opened == true else {
            report(name, false, "影片開不起來")
            return
        }
        Demo.spin(0.4)
        model.setSourceKind(.camera)
        model.scrubVideo(to: 2.4, editing: false)
        Demo.spin(0.4)
        if model.videoPlaying { problems.append("來源換成鏡頭之後影片還在播") }

        // 3. 到了時間自動發射：從頭播、只播一次、播完自動停止、來源換回鏡頭
        if Voice.available { model.setVoiceOnly(true) }
        rearm(12, 29, 59.0)
        _ = sent.take()
        _ = ptt.take()
        if Demo.wait(timeout: 4, until: { model.txPhase != .idle }) {
            let late = model.clock().timeIntervalSince(moment(12, 30))
            if late < 0 || late > 0.5 { problems.append(String(format: "開始的時間不對：比 12:30:00 %@ %.2f 秒", late < 0 ? "早" : "晚", abs(late))) }
            if !model.scheduledRun || settings.sourceKind != .video || model.scheduleSummary != "定時發射中" {
                problems.append("開始之後的狀態不對（定時發射中 \(model.scheduledRun)、來源 \(settings.sourceKind.rawValue)、頂列「\(model.scheduleSummary)」）")
            }
            var onAirLate: Double?
            var played = false
            var sentVoice = false
            let finished = Demo.wait(timeout: 25) {
                if onAirLate == nil, model.isOnAir { onAirLate = model.clock().timeIntervalSince(moment(12, 30)) }
                if model.txPhase != .idle, model.voiceTxOn || model.displayedTransmitVoiceLayout != nil { sentVoice = true }
                if model.txPhase != .idle, model.videoPlaying { played = true }
                return model.txPhase == .idle
            }
            if !finished {
                problems.append("影片播完之後沒有自動停止")
                model.stopTransmit()
                _ = Demo.wait(timeout: 10) { model.txPhase == .idle }
            }
            if !played { problems.append("開始之後影片沒有播放") }
            if sentVoice || (Voice.available && !model.pureVoiceSelected) { problems.append("定時發射開啟了語音，或結束後未恢復純語音") }
            Demo.spin(0.3)   // PTT 的放開在背景佇列上做
            if ptt.take() != [true, false] { problems.append("PTT 不是「按下一次、放開一次」") }
            let frames = Demo.receive(sent.take() + Demo.silence(seconds: 0.5)).flatMap(\.frames)
            let good = frames.filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }
            let count = model.txFramesSent
            if count < 4 || count > 6 { problems.append("送出 \(count) 張，預期 4–6 張") }
            if good.count != count || frames.count != count { problems.append("送出 \(count) 張，解回來 \(good.count) 張") }
            if let head = good.first?.rgb, let tail = good.last?.rgb {
                if difference(head, first) >= difference(head, last) { problems.append("第一張不是影片開頭的畫面（沒有從頭播）") }
                if difference(tail, last) >= difference(tail, first) { problems.append("最後一張不是影片結尾的畫面") }
            }
            if settings.sourceKind != .camera { problems.append("結束之後來源沒有換回鏡頭") }
            if model.scheduledRun || !model.scheduleArmed || next() != "12:45" {
                problems.append("結束之後的狀態不對（定時發射中 \(model.scheduledRun)、開著 \(model.scheduleArmed)、下一次 \(next())）")
            }
            if model.scheduleLastEvent != "12:30 送出 \(count) 張" { problems.append("記下來的結果是「\(model.scheduleLastEvent ?? "沒有")」") }
            if let notice = model.notice { problems.append("結束之後底列有訊息：\(notice)") }
            details.append(String(format: "12:30:00 過了 %.2f 秒開始、%.2f 秒開始送音訊，送出 %d 張、解回 %d 張，來源換回鏡頭",
                                  late, onAirLate ?? -1, count, good.count))
        } else {
            problems.append("到了 12:30 沒有開始發射（\(model.scheduleLastEvent ?? "沒有記下結果")）")
        }

        if Voice.available { model.setVoiceOnly(false) }
        // 3b. 影片停在開頭、那一格先前已經當預覽取過了（沒有勾循環播放的影片開了之後就是這樣），來源再換成鏡頭：
        //     到了時間手上沒有影片的畫面，影片也不必移動位置，照樣要從開頭那一格送起。順便換一個間隔（每 5 分鐘）
        settings.loopVideo = false
        model.setSourceKind(.video)
        model.scrubVideo(to: 0, editing: false)
        Demo.spin(0.5)
        model.setSourceKind(.camera)
        settings.scheduleIntervalMinutes = 5
        rearm(12, 34, 59.0)
        _ = sent.take()
        _ = ptt.take()
        if Demo.wait(timeout: 4, until: { model.txPhase != .idle }), Demo.wait(timeout: 25, until: { model.txPhase == .idle }) {
            Demo.spin(0.3)
            let frames = Demo.receive(sent.take() + Demo.silence(seconds: 0.5)).flatMap(\.frames)
            let good = frames.filter { $0.decoded && $0.headerOK && $0.callsign == "N0CALL" }
            let count = model.txFramesSent
            if model.scheduleLastEvent != "12:35 送出 \(count) 張" || count < 4 || count > 6 || good.count != count {
                problems.append("影片停在開頭、來源是鏡頭：記下來的是「\(model.scheduleLastEvent ?? "沒有")」，解回來 \(good.count) 張")
            }
            if let head = good.first?.rgb, difference(head, first) >= difference(head, last) {
                problems.append("影片停在開頭、來源是鏡頭：第一張不是影片開頭的畫面")
            }
            if ptt.take() != [true, false] { problems.append("影片停在開頭、來源是鏡頭：PTT 不是「按下一次、放開一次」") }
            if settings.sourceKind != .camera || next() != "12:40" {
                problems.append("影片停在開頭、來源是鏡頭：結束之後來源是 \(settings.sourceKind.rawValue)、下一次 \(next())")
            }
            details.append("影片停在開頭、來源是鏡頭時（每 5 分鐘）也送出 \(count) 張")
        } else {
            problems.append("影片停在開頭、來源是鏡頭：到了 12:35 沒有發射，或沒有自己結束（\(model.scheduleLastEvent ?? "沒有記下結果")）")
            model.stopTransmit()
            _ = Demo.wait(timeout: 10) { model.txPhase == .idle }
        }
        settings.scheduleIntervalMinutes = 15
        settings.loopVideo = true

        // 4. 到了時間正在發射（自己按的）：那一次跳過，正在進行的發射不受影響
        model.setSourceKind(.video)
        Demo.spin(0.3)
        rearm(12, 44, 59.0)
        _ = ptt.take()
        model.startTransmit()
        if let event = waitForEvent("12:45") {
            if !event.contains("正在發射") { problems.append("正在發射時到了時間：記下來的是「\(event)」") }
        } else {
            problems.append("正在發射時到了時間：沒有記下結果")
        }
        if model.txPhase == .idle || model.scheduledRun { problems.append("正在發射時到了時間：原來的發射被打斷，或被當成定時發射") }
        _ = Demo.wait(timeout: 10) { model.txPhase == .transmitting }
        model.stopTransmit()
        if !Demo.wait(timeout: 10, until: { model.txPhase == .idle }) { problems.append("自己按的發射停不下來") }
        Demo.spin(0.3)
        if ptt.take() != [true, false] { problems.append("正在發射時到了時間：PTT 不是「按下一次、放開一次」") }
        if next() != "13:00" { problems.append("12:45 過了之後下一次是 \(next())，應該是 13:00") }

        // 5. 到了時間正在收別人的畫面：跳過；把那個選項關掉就照常發射。
        //    這裡是對方連續送的時候兩張之間的空檔：到時間的前一秒多還同步著，那一瞬間剛好沒有
        rearm(12, 59, 58.6)
        var signal = RxUpdate()
        signal.synced = true
        signal.modeID = 12
        model.apply(signal)
        model.apply(RxUpdate())
        if model.synced { problems.append("測試的前提不對：同步的狀態沒有清掉") }
        if let event = waitForEvent("13:00") {
            if !event.contains("正在收別人的畫面") { problems.append("正在收畫面時到了時間：記下來的是「\(event)」") }
        } else {
            problems.append("正在收畫面時到了時間：沒有記下結果")
        }
        if model.txPhase != .idle { problems.append("正在收畫面時到了時間：還是發射了") }
        settings.scheduleSkipWhenBusy = false
        rearm(13, 14, 59.2)
        model.synced = true
        if Demo.wait(timeout: 4, until: { model.txPhase == .transmitting }) {
            model.stopTransmit()
            _ = Demo.wait(timeout: 10) { model.txPhase == .idle }
            if waitForEvent("13:15")?.contains("送出") != true { problems.append("選項關掉之後：記下來的是「\(model.scheduleLastEvent ?? "沒有")」") }
        } else {
            problems.append("「正在收畫面時不發射」關掉之後，到了時間沒有發射")
            _ = Demo.wait(timeout: 10) { model.txPhase == .idle }
        }
        settings.scheduleSkipWhenBusy = true
        model.synced = false
        Demo.spin(0.3)
        _ = ptt.take()

        // 6. 最後一分鐘倒數；時鐘一下子跳過那個時刻（電腦剛睡醒）不補發；時鐘被往回調、改了間隔，下一次跟著重算
        rearm(13, 29, 50.0)
        Demo.spin(0.3)
        if !(8...10).contains(model.scheduleCountdown ?? -1) || !model.scheduleSummary.hasSuffix("秒後發射") {
            problems.append("最後一分鐘的倒數不對：\(model.scheduleCountdown.map { "\($0)" } ?? "沒有")，頂列「\(model.scheduleSummary)」")
        }
        setClock(13, 30, 30.0)
        if let event = waitForEvent("13:30") {
            if !event.contains("錯過了時間") { problems.append("錯過了時間：記下來的是「\(event)」") }
        } else {
            problems.append("錯過了時間：沒有記下結果")
        }
        if model.txPhase != .idle || !ptt.take().isEmpty { problems.append("錯過了時間卻補發了") }
        if next() != "13:45" { problems.append("錯過 13:30 之後下一次是 \(next())，應該是 13:45") }
        setClock(13, 2, 0)
        Demo.spin(0.3)
        if next() != "13:15" { problems.append("時鐘調回 13:02 之後下一次是 \(next())，應該是 13:15") }
        settings.scheduleIntervalMinutes = 5
        let five = next()
        settings.scheduleIntervalMinutes = 60
        let sixty = next()
        settings.scheduleIntervalMinutes = 15
        if five != "13:05" || sixty != "14:00" || next() != "13:15" {
            problems.append("改間隔之後下一次的時刻不對：每 5 分鐘 \(five)、每 60 分鐘 \(sixty)、改回 15 分鐘 \(next())")
        }

        // 7. 沒有呼號：不發射
        rearm(14, 14, 59.3)
        settings.callsign = ""
        if waitForEvent("14:15")?.contains("還沒設定呼號") != true { problems.append("沒有呼號：記下來的是「\(model.scheduleLastEvent ?? "沒有")」") }
        if model.txPhase != .idle || !ptt.take().isEmpty { problems.append("沒有呼號卻發射了") }
        settings.callsign = "N0CALL"

        // 8. 影片一直沒有播完（開始之後來源被換成鏡頭，影片停住了）：超過上限自動停止
        //    上限是影片 3 秒＋兩張 2.08 秒＋測試時改成的 1 秒
        rearm(14, 29, 59.0)
        _ = sent.take()
        if Demo.wait(timeout: 5, until: { model.txPhase == .transmitting }) {
            let began = Date()
            model.setSourceKind(.camera)
            let stopped = Demo.wait(timeout: 14) { model.txPhase == .idle }
            let took = Date().timeIntervalSince(began)
            Demo.spin(0.3)
            if !stopped {
                problems.append("影片沒有播完：超過上限之後沒有自動停止")
                model.stopTransmit()
                _ = Demo.wait(timeout: 10) { model.txPhase == .idle }
            } else if took < 4 || took > 9 {
                problems.append(String(format: "影片沒有播完：%.1f 秒後停止，預期 6 秒左右", took))
            }
            if model.scheduleLastEvent?.contains("自動停止") != true || model.notice?.contains("自動停止") != true {
                problems.append("超過上限自動停止：記下來的是「\(model.scheduleLastEvent ?? "沒有")」，底列「\(model.notice ?? "沒有")」")
            }
            if ptt.take() != [true, false] { problems.append("超過上限自動停止：PTT 不是「按下一次、放開一次」") }
            if settings.sourceKind != .camera { problems.append("發射中自己換的來源，結束之後被換掉了") }
            details.append(String(format: "影片沒有播完時 %.1f 秒後自動停止", took))
        } else {
            problems.append("到了 14:30 沒有開始發射（\(model.scheduleLastEvent ?? "沒有記下結果")）")
        }

        // 9. 關掉：不再有下一次，睡眠的宣告也收回
        model.setScheduleArmed(false)
        if model.scheduleNextFire != nil || model.scheduleSummary != "定時發射" { problems.append("關掉之後還有下一次的時刻") }
        let heldWhileOff = holdsIdleSleepAssertion()
        if let heldWhileOn, let heldWhileOff {
            if !heldWhileOn { problems.append("開著的時候沒有向系統宣告不要睡眠") }
            if heldWhileOff { problems.append("關掉之後睡眠的宣告沒有收回") }
            details.append("開著的時候有不要睡眠的宣告、關掉就收回")
        } else {
            details.append("睡眠的宣告查不到（pmset 不能用），沒有檢查")
        }

        // 10. 上次選的影片檔：啟動時自動開啟（來源是鏡頭，所以只開啟、不播放）；檔案不在了就當作沒有
        for (path, expected) in [(url.path, true), (url.path + ".missing", false)] {
            let again = AppSettings(store: nil)
            again.sourceKind = .camera
            again.videoPath = path
            let second = AppModel(settings: again, live: true)
            second.start()
            let reopened = Demo.wait(timeout: expected ? 10 : 1) { second.videoName != nil }
            Demo.spin(0.3)
            if reopened != expected || second.videoPlaying {
                problems.append(expected ? "上次選的影片檔啟動時沒有自動開啟（或自己播起來了）" : "不存在的影片檔被當成開啟了")
            }
            second.shutdown()
        }
        details.append("上次選的影片檔啟動時自動開啟")

        report(name, problems.isEmpty, problems.isEmpty
               ? details.joined(separator: "；") + "；沒有影片、沒有呼號、正在發射、正在收畫面、錯過時間的那幾次都沒有發射"
               : problems.joined(separator: "；"))
    }

    // MARK: 序列埠

    /// 沒有接序列埠轉接器時只能測錯誤的處理：打不開的埠要回報原因，不能當掉或卡住。
    private static func testSerialErrors() {
        let ports = SerialPTT.availablePorts()
        do {
            try SerialPTT(path: "/dev/cu.nbtv-selftest-nonexistent", line: .rts).key(true)
            report("序列埠 PTT 的錯誤處理", false, "打不開的序列埠沒有報錯")
        } catch {
            report("序列埠 PTT 的錯誤處理", true, "\(error.localizedDescription)；系統上有 \(ports.count) 個序列埠，沒有去動它們")
        }
        // 用一個虛擬終端機（pty）走一遍「開啟 → 設定控制線 → 放開」。pty 沒有真的控制線，
        // 所以這只能確認這段程式跑得完、該報錯時報錯；真的 RTS／DTR 有沒有動要接硬體才知道。
        let master = posix_openpt(O_RDWR | O_NOCTTY)
        guard master >= 0, grantpt(master) == 0, unlockpt(master) == 0, let name = ptsname(master) else {
            report("序列埠 PTT（虛擬終端機）", nil, "開不了虛擬終端機")
            return
        }
        defer { close(master) }
        let path = String(cString: name)
        var outcomes: [String] = []
        for line in [SerialLine.rts, .dtr] {
            let ptt = SerialPTT(path: path, line: line)
            do {
                try ptt.key(true)
                try ptt.key(false)
                outcomes.append("\(line.title)：按下、放開都沒有報錯")
            } catch {
                outcomes.append("\(line.title)：\(error.localizedDescription)")
            }
        }
        report("序列埠 PTT（虛擬終端機 \(path)）", true, outcomes.joined(separator: "；") + "。真的控制線沒有測")
    }

    // MARK: 介面的語言

    /// 一句話裡要填的值，依位置排好的型別（%1$@ 這種指定位置的照它指定的）：「@」「d」「f」。
    private static func placeholders(_ text: String) -> [String] {
        var found: [(position: Int, kind: String)] = []
        let characters = Array(text)
        var index = 0, next = 0
        while index < characters.count {
            guard characters[index] == "%" else {
                index += 1
                continue
            }
            var cursor = index + 1
            if cursor < characters.count, characters[cursor] == "%" {   // %% 是一個百分比符號
                index = cursor + 1
                continue
            }
            var digits = ""
            while cursor < characters.count, characters[cursor].isNumber {
                digits.append(characters[cursor])
                cursor += 1
            }
            var explicit: Int?
            if cursor < characters.count, characters[cursor] == "$" {
                explicit = Int(digits)
                cursor += 1
            }
            while cursor < characters.count, "0123456789.-+ #l".contains(characters[cursor]) { cursor += 1 }
            guard cursor < characters.count, "@dfs".contains(characters[cursor]) else {
                index += 1
                continue
            }
            next += 1
            found.append((explicit ?? next, String(characters[cursor])))
            index = cursor + 1
        }
        return found.sorted { $0.position < $1.position }.map(\.kind)
    }

    /// 介面的語言：系統的語言對到哪一份翻譯、四份翻譯齊不齊、要填的值對不對得上，以及查表本身。
    /// （原始碼裡的每一句有沒有都翻到，是建置時由 Localization/check_strings.py 對著原始碼檢查的；這裡檢查的是 app 裡實際帶著的檔案。）
    private static func testLocalization() {
        let name = "介面的語言：偵測、翻譯表與查表"
        defer { L10n.use(L10n.source) }
        var problems: [String] = []

        // 1. 系統的語言清單 → 用哪一種語言。清單裡排最前面、而且有翻譯的那一個；都沒有就是英文
        let cases: [([String], String)] = [
            (["zh-Hant-TW"], "zh-Hant"), (["zh-TW"], "zh-Hant"), (["zh-HK"], "zh-Hant"), (["zh-Hant-HK", "en-HK"], "zh-Hant"),
            (["zh-Hans-CN"], "zh-Hans"), (["zh-CN"], "zh-Hans"), (["zh-SG"], "zh-Hans"), (["zh-Hans-TW", "zh-Hant-TW"], "zh-Hans"),
            (["ja-JP"], "ja"), (["ja"], "ja"), (["es-ES"], "es"), (["es-MX"], "es"), (["es-419"], "es"), (["es-US", "en-US"], "es"),
            (["en-US"], "en"), (["en-GB"], "en"), (["en-AU", "zh-Hant-TW"], "en"),
            (["fr-FR"], "en"), (["ko-KR"], "en"), (["de-DE"], "en"), (["pt-BR"], "en"), (["ru-RU"], "en"), (["th-TH", "en-TH"], "en"),
            (["fr-FR", "ja-JP"], "ja"), (["ko-KR", "zh-Hant-TW", "en-US"], "zh-Hant"), ([], "en"),
        ]
        for (preferences, expected) in cases {
            let got = L10n.language(forPreferences: preferences)
            if got != expected { problems.append("系統語言 \(preferences) 應該用 \(expected)，結果是 \(got)") }
        }

        // 2. 四份翻譯：每一份的句子都一樣多、同樣的那幾句，沒有空的，要填的值和原文對得上
        var tables: [String: [String: String]] = [:]
        for language in L10n.languages where language != L10n.source {
            let table = L10n.loadTable(language)
            tables[language] = table
            if table.count < 250 { problems.append("\(language) 的翻譯表只有 \(table.count) 句（檔案不在 app 裡，或讀不懂）") }
            for (key, value) in table {
                let original = key.hasSuffix("#1") ? String(key.dropLast(2)) : key
                if value.trimmingCharacters(in: .whitespaces).isEmpty, !original.trimmingCharacters(in: .whitespaces).isEmpty {
                    problems.append("\(language)：「\(key.prefix(20))」的翻譯是空的")
                }
                if placeholders(value) != placeholders(original) {
                    problems.append("\(language)：「\(key.prefix(24))」要填的值對不上（原文 \(placeholders(original))，翻譯 \(placeholders(value))）")
                }
            }
        }
        let plain = tables.mapValues { Set($0.keys.filter { !$0.hasSuffix("#1") }) }
        if let reference = plain["en"] {
            for (language, keys) in plain where keys != reference {
                problems.append("\(language) 和英文的句子不一樣：多了 \(keys.subtracting(reference).count) 句、少了 \(reference.subtracting(keys).count) 句")
            }
            // 原文必須是繁體字；簡體中文的翻譯裡不能留著繁體字（挑幾個兩邊寫法不同的常用字來看）
            let traditionalOnly = Set("設檔訊號畫發鏡會時這個裝輸連線網頻預選擇開關張圖顯還沒電錯誤麥風權隱與產儲無從聲隨"), simplifiedOnly = Set("设档讯号画发镜会时这个装输连线网频预选择开关张图显还没电错误麦风权隐与产储无从声随")
            for key in reference where key.contains(where: { simplifiedOnly.contains($0) }) { problems.append("原文裡有簡體字：「\(key.prefix(20))」") }
            for (key, value) in tables["zh-Hans"] ?? [:] where value.contains(where: { traditionalOnly.contains($0) }) {
                problems.append("簡體中文的翻譯裡有繁體字：「\(key.prefix(16))」→「\(value.prefix(16))」")
            }
        }

        // 3. 查表：每種語言各看幾句（含要填值的、調換順序的、單數的），不支援的語言用英文
        let samples: [(String, [String])] = [   // 依序是 zh-Hant、zh-Hans、ja、es、en
            (L10n.source, ["開始發射", "第 3 張", "1 張", "2 張", "無法控制 /dev/x 的 RTS：原因", "模式 11"]),
            ("zh-Hans", ["开始发射", "第 3 张", "1 张", "2 张", "无法控制 /dev/x 的 RTS：原因", "模式 11"]),
            ("ja", ["送信開始", "3 枚目", "1 枚", "2 枚", "/dev/x の RTS を制御できません：原因", "モード 11"]),
            ("es", ["Transmitir", "Imagen 3", "1 imagen", "2 imágenes", "No se puede controlar la línea RTS de /dev/x: 原因", "Modo 11"]),
            ("en", ["Start transmitting", "Frame 3", "1 frame", "2 frames", "Cannot control RTS on /dev/x: 原因", "Mode 11"]),
            ("fr", ["Start transmitting", "Frame 3", "1 frame", "2 frames", "Cannot control RTS on /dev/x: 原因", "Mode 11"]),
        ]
        for (language, expected) in samples {
            L10n.use(language)
            let got = [L("開始發射"), L("第 %d 張", 3), L("%d 張", 1), L("%d 張", 2), L("無法控制 %@ 的 %@：%@", "/dev/x", "RTS", "原因"), L("模式 %d", 11)]
            if got != expected { problems.append("\(language)：查出來的是 \(got)") }
            if language != "fr", L10n.language != language { problems.append("改用 \(language) 之後目前的語言是 \(L10n.language)") }
            // 每個語言都有 app 的名稱與系統權限的說明
            let info = Bundle.main.url(forResource: "InfoPlist", withExtension: "strings", subdirectory: nil, localization: L10n.language)
                .flatMap { NSDictionary(contentsOf: $0) as? [String: String] } ?? [:]
            let expectedName = AppIdentity.instance.map { "NBeeTV \($0)" } ?? "NBeeTV"
            if L10n.appName != expectedName || AppIdentity.windowTitle != expectedName + " " + NBTV.version {
                problems.append("\(language) 的主視窗名稱或版號不符：\(AppIdentity.windowTitle)")
            }
            if (L10n.appName ?? "").isEmpty || (info["NSCameraUsageDescription"] ?? "").isEmpty ||
                (info["NSMicrophoneUsageDescription"] ?? "").isEmpty || (info["NSLocalNetworkUsageDescription"] ?? "").isEmpty {
                problems.append("\(L10n.language) 的 InfoPlist.strings 少了名稱或權限的說明")
            }
        }
        // 沒有翻譯的句子原樣顯示（不會變成空的或當掉）
        L10n.use("en")
        let untranslated = "這一句" + "沒有翻譯 %d"   // 拆開來寫：建置時的檢查會把 L 後面直接寫的句子都當成要翻譯的
        if L(untranslated, 5) != "這一句沒有翻譯 5" { problems.append("沒有翻譯的句子沒有原樣顯示") }

        let counts = L10n.languages.filter { $0 != L10n.source }.map { "\($0) \(tables[$0]?.count ?? 0) 句" }.joined(separator: "、")
        report(name, problems.isEmpty, problems.isEmpty
               ? "系統語言 \(cases.count) 種情形都對到該用的語言；翻譯表 \(counts)，句子相同、要填的值都對得上；這台電腦目前會用 \(L10n.systemLanguage())"
               : problems.prefix(8).joined(separator: "；") + (problems.count > 8 ? "…（共 \(problems.count) 個問題）" : ""))
    }

    // MARK: 用 CAT 指令的 PTT（Hamlib）

    /// 假的 rigctld：聽本機的一個臨時連接埠。前 dropFirst 條連線一接起來就掛斷；之後的每一條，讀到指令就回 reply
    /// （reply 是 nil 的話接起來之後一直不回）。用來重現真的 rigctld 剛啟動時偶爾把連線掛斷、以及電台沒有回應的情形。
    /// 給了 respond 的話，回什麼由它照收到的指令（「T 1」「T 0」）決定，回 nil 就是不回；收到的指令都記在 commands 裡。
    private final class FakeRigctld {
        private(set) var port = 0
        private let listener: Int32
        private let lock = NSLock()
        private var accepted = 0
        private var held: [Int32] = []
        private var received: [String] = []

        var connections: Int {
            lock.lock()
            defer { lock.unlock() }
            return accepted
        }

        /// 到目前為止收到的指令（去掉換行）
        var commands: [String] {
            lock.lock()
            defer { lock.unlock() }
            return received
        }

        init?(dropFirst: Int, reply: String?, holdPTT: Bool = false, respond: ((String) -> String?)? = nil) {
            listener = socket(AF_INET, SOCK_STREAM, 0)
            guard listener >= 0 else { return nil }
            var address = sockaddr_in()
            address.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
            address.sin_family = sa_family_t(AF_INET)
            address.sin_addr.s_addr = inet_addr("127.0.0.1")
            var length = socklen_t(MemoryLayout<sockaddr_in>.size)
            let ready = withUnsafeMutablePointer(to: &address) { pointer in
                pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                    bind(listener, $0, length) == 0 && listen(listener, 8) == 0 && getsockname(listener, $0, &length) == 0
                }
            }
            guard ready else {
                close(listener)
                return nil
            }
            port = Int(UInt16(bigEndian: address.sin_port))
            // 執行緒只帶著這個數字，不抓住 self。名稱不能和屬性 listener 一樣：上面的閉包用的是屬性，
            // 同一個範圍裡後面再宣告同名的區域變數，Xcode 26 的 Swift 會當成「宣告之前就用到」而編不過。
            let listeningSocket = self.listener
            Thread.detachNewThread { [weak self] in
                while true {
                    let client = accept(listeningSocket, nil, nil)
                    guard client >= 0, let self else { return }
                    self.lock.lock()
                    self.accepted += 1
                    let number = self.accepted
                    self.lock.unlock()
                    var one: Int32 = 1
                    setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
                    if number <= dropFirst {
                        close(client)
                    } else if let respond {
                        var buffer = [UInt8](repeating: 0, count: 64)
                        let count = recv(client, &buffer, buffer.count, 0)
                        let command = String(decoding: buffer[0..<max(0, count)], as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
                        self.lock.lock()
                        self.received.append(command)
                        self.lock.unlock()
                        if let answer = respond(command) {
                            _ = Array(answer.utf8).withUnsafeBufferPointer { send(client, $0.baseAddress, $0.count, 0) }
                            if holdPTT, command == "T 1" {
                                // 這類服務以連線持有 PTT。第一個用戶端若先斷線，測試必須能分辨。
                                var ready = pollfd(fd: client, events: Int16(POLLIN), revents: 0)
                                if poll(&ready, 1, 5000) > 0 {
                                    let count = recv(client, &buffer, buffer.count, 0)
                                    let next = String(decoding: buffer[0..<max(0, count)], as: UTF8.self)
                                        .trimmingCharacters(in: .whitespacesAndNewlines)
                                    self.lock.lock()
                                    self.received.append(count > 0 ? next : "EOF")
                                    self.lock.unlock()
                                    if count > 0, let result = respond(next) {
                                        _ = Array(result.utf8).withUnsafeBufferPointer { send(client, $0.baseAddress, $0.count, 0) }
                                    }
                                }
                            }
                            close(client)
                        } else {
                            self.lock.lock()
                            self.held.append(client)
                            self.lock.unlock()
                        }
                    } else if let reply {
                        var buffer = [UInt8](repeating: 0, count: 64)
                        _ = recv(client, &buffer, buffer.count, 0)
                        _ = Array(reply.utf8).withUnsafeBufferPointer { send(client, $0.baseAddress, $0.count, 0) }
                        close(client)
                    } else {
                        self.lock.lock()
                        self.held.append(client)   // 接起來之後不回也不掛斷，到 stop 為止
                        self.lock.unlock()
                    }
                }
            }
        }

        func stop() {
            close(listener)
            lock.lock()
            for client in held { close(client) }
            held.removeAll()
            lock.unlock()
        }
    }

    /// 在本機模擬連線結束時釋放 PTT 的服務，以及一個指令一條連線的舊服務。
    private static func testCATSession() {
        let name = "rigctld 發射期間保留 PTT 連線"
        for persistent in [true, false] {
            guard let rig = FakeRigctld(dropFirst: 0, reply: nil, holdPTT: persistent, respond: { _ in "RPRT 0\r\n" })
                else { return report(name, false, "開不了假電台") }
            defer { rig.stop() }
            let ptt = RigctldPTT(host: "127.0.0.1", port: String(rig.port))
            do {
                let start = ProcessInfo.processInfo.systemUptime
                try ptt.key(true)
                let elapsed = ProcessInfo.processInfo.systemUptime - start
                Demo.spin(persistent ? 1.2 : 0.1)
                guard ptt.isGuarded, rig.commands == ["T 1"] else {
                    try? ptt.key(false)
                    return report(name, false, "PTT 提前放開或重複按下，指令 \(rig.commands)")
                }
                try ptt.key(false)
                guard elapsed < 1.8, !ptt.isGuarded, rig.commands == ["T 1", "T 0"], rig.connections == (persistent ? 1 : 2) else {
                    return report(name, false, "連線 \(rig.connections) 次，按下耗時 \(elapsed) 秒，指令 \(rig.commands)")
                }
            } catch { return report(name, false, error.localizedDescription) }
        }
        report(name, true, "同一條連線維持 1.2 秒後放開，舊服務只重連放開")
    }

    private static func testCATReadBeforePTT() {
        let name = "背景查頻與 PTT 的順序"
        guard Voice.available else { return report(name, nil, "未編入語音") }
        let finishRead = DispatchSemaphore(value: 0)
        guard let rig = FakeRigctld(dropFirst: 0, reply: nil, respond: { _ in
            _ = finishRead.wait(timeout: .now() + 1)
            return "get_freq:\nFrequency: 7140125\nRPRT 0\n"
        }) else { return report(name, false, "開不了假電台") }
        defer { rig.stop() }
        let ptt = RecordingPTT()
        let settings = AppSettings(store: nil)
        settings.pttMode = .rigctld
        settings.rigHost = "127.0.0.1"
        settings.rigPort = String(rig.port)
        settings.reporterEnabled = true
        settings.callsign = "N0CALL"
        settings.voiceOnly = true
        settings.voiceOnlyLayout = .voiceOnlyV2
        settings.debugPTTDriver = { ptt }
        let model = AppModel(settings: settings, live: true)
        model.debugUseSimulatedOutput(sink: nil)
        defer { model.shutdown() }
        let now = ProcessInfo.processInfo.systemUptime
        model.pollReporterCAT(now: now)
        model.pollReporterCAT(now: now + 1)
        guard Demo.wait(timeout: 2, until: { rig.commands == ["+f"] }) else {
            return report(name, false, "未開始查頻")
        }
        // 純語音不需要等第一張圖編碼，會立即嘗試按下 PTT。
        model.startTransmit()
        Demo.spin(0.10)
        let waited = model.txPhase == .starting && ptt.take().isEmpty
        model.stopTransmit()
        finishRead.signal()
        let read = Demo.wait(timeout: 2) { model.reporterFrequency == "7140.125" }
        Demo.spin(0.1)
        guard waited, read, model.txPhase == .idle, ptt.take().isEmpty else {
            return report(name, false, "等候中取消仍有按放，或未完成首次查頻")
        }
        model.pollReporterCAT(now: now + 5)
        guard Demo.wait(timeout: 2, until: { rig.commands == ["+f", "+f"] }) else {
            return report(name, false, "未再次查頻")
        }
        model.startTransmit()
        Demo.spin(0.10)
        let pending = model.txPhase == .starting && ptt.take().isEmpty
        finishRead.signal()
        let started = Demo.wait(timeout: 3) { model.txPhase == .transmitting }
        model.abortTransmit()
        let released = Demo.wait(timeout: 2) { model.canControlCAT }
        report(name, pending && started && released && ptt.take() == [true, false], "等候中取消不按 PTT，正常發射時只按放一次")
    }

    /// 僅測試設定與收發判斷，沒有建立通報連線。
    private static func testReporter() {
        let name = "FreeDV Reporter 設定與通報條件"
        guard Voice.available else { return report(name, nil, "未編入語音") }
        let suite = "nbtv-reporter-test-\(UUID())"
        guard let store = UserDefaults(suiteName: suite) else { return report(name, false, "無法建立測試設定") }
        defer { store.removePersistentDomain(forName: suite) }
        let settings = AppSettings(store: store)
        let model = AppModel(settings: settings, live: false)
        guard !settings.reporterEnabled, settings.reporterGrid.isEmpty, settings.reporterKHz.isEmpty else {
            return report(name, false, "通報應預設關閉且不預填網格或頻率")
        }
        settings.callsign = "W1AW"
        settings.reporterGrid = "FN31"
        model.reporterFrequency = "7140.125"
        settings.voiceOnly = true
        var ok = model.reporterActivity(receiving: true) == .off
        let defaultMessage = "NBeeTV " + NBTV.version
        ok = ok && !model.applyReporterMessage("disabled") && model.reporterPublicMessage == defaultMessage
        settings.reporterEnabled = true
        ok = ok && model.reporterPublicMessage == defaultMessage
        let message = "CQ 台灣 📻 \"V2\""
        ok = ok && model.applyReporterMessage("  \(message)  ") && model.reporterPublicMessage == message
        for invalid in ["a\nb", "a\0b", String(repeating: "台", count: 81)] {
            ok = ok && !model.applyReporterMessage(invalid) && model.reporterPublicMessage == message
        }
        let loaded = AppSettings(store: store)
        ok = ok && AppModel(settings: loaded, live: false).reporterPublicMessage == defaultMessage
        ok = ok && model.applyReporterMessage(String(repeating: "📻", count: 80))
        ok = ok && model.applyReporterMessage("  ") && model.reporterPublicMessage.isEmpty
        ok = ok && loaded.reporterEnabled && loaded.reporterGrid == "FN31" && loaded.reporterKHz == "7140.125"
        for layout in [VoiceLayout.voiceOnlyV1, .voiceOnlyV2] {
            settings.voiceOnlyLayout = layout
            let expectedLabel = layout == .voiceOnlyV2 ? "RADEV2" : "RADEV1"
            ok = ok && model.reporterActivity(receiving: true) == .receiving && model.reporterActivity(receiving: false) == .off
                && model.reporterModeLabel == expectedLabel
        }
        for mode in [ReceiveMode.noraV1, .noraV2, .mondrian] {
            settings.receiveMode = mode
            ok = ok && model.reporterActivity(receiving: true) == .off
        }
        settings.receiveMode = .automatic
        ok = ok && model.reporterActivity(receiving: true) == .receiving
        settings.voiceOnly = false
        settings.txModeID = 10
        ok = ok && model.reporterActivity(receiving: true) == .off
        model.setPictureVoiceEnabled(true)
        ok = ok && model.reporterActivity(receiving: true) == .receiving && model.reporterModeLabel == "RADEV2 (NBeeTV)"
        model.reporterEditing = true
        ok = ok && model.reporterActivity(receiving: true) == .off
        model.reporterEditing = false
        settings.voiceLayout = .standard   // 短波模式 10 永遠自動使用分頻 V2
        ok = ok && model.reporterActivity(receiving: true) == .receiving && model.reporterModeLabel == "RADEV2 (NBeeTV)"
        model.setPictureVoiceEnabled(false)
        ok = ok && model.reporterActivity(receiving: true) == .off
        model.setPictureVoiceEnabled(true)
        settings.txModeID = 3
        ok = ok && model.reporterActivity(receiving: true) == .receiving && model.reporterModeLabel == "RADEV2 (NBeeTV)"
        model.txPhase = .transmitting
        ok = ok && model.reporterActivity(receiving: false) == .off

        var rx = RxUpdate(voiceSynced: true, voiceSnrDb: 5.25)
        ok = ok && AppModel.reporterSpots(rx, pure: .voiceOnlyV1) == [.radeV1(5.25)]
        ok = ok && AppModel.reporterSpots(rx, pure: .voiceOnlyV2) == [.radeV2(5.25)]
        rx.voiceSynced = false
        ok = ok && AppModel.reporterSpots(rx, pure: .voiceOnlyV2).isEmpty
        rx.monitoredVoice = .radeV1(-4.5)
        ok = ok && AppModel.reporterSpots(rx, pure: nil) == [.radeV1(-4.5)]
        rx.monitoredVoice = .radeV2(-3.5)
        ok = ok && AppModel.reporterSpots(rx, pure: nil) == [.radeV2(-3.5)]
        rx.monitoredVoice = .radeV2(.nan)
        ok = ok && AppModel.reporterSpots(rx, pure: nil).isEmpty
        rx.monitoredVoice = nil
        var frame = DecodedFrame(modeID: 10, decoded: true, modelMissing: false, headerOK: true,
                                 callsign: "K1ABC", sequence: 0, snrDb: 12, offsetHz: 0, airtimeFactor: 1.8, rgb: nil)
        rx.frames = [frame]
        ok = ok && AppModel.reporterSpots(rx, pure: nil).isEmpty
        rx.monitoredVoice = .nbeeTV("", 0)
        ok = ok && AppModel.reporterSpots(rx, pure: nil) == [.nbeeTV("", 0)]
        frame.radeV2SnrDb = -2.25
        rx.frames = [frame]
        ok = ok && AppModel.reporterSpots(rx, pure: nil) == [.nbeeTV("K1ABC", -2.25)]
        // HQ 漸進／軟標頭解圖由 hqIdentity 帶入呼號，以及模型缺檔但標頭 CRC 通過時仍照常回報發射方呼號
        let hqRecovered = DecodedFrame(modeID: 8, decoded: true, modelMissing: false, headerOK: false,
                                       callsign: "", sequence: 0, snrDb: 4, offsetHz: 0, hqGroups: 2, hqReceived: 2,
                                       hqIdentity: .init(receptionID: 7, pictureNumber: 1, callsign: "BX4ACP"),
                                       airtimeFactor: 1.8, radeV2SnrDb: 3.5, rgb: nil)
        rx.frames = [hqRecovered]
        ok = ok && AppModel.reporterSpots(rx, pure: nil) == [.nbeeTV("BX4ACP", 3.5)]
        let hqUndecoded = DecodedFrame(modeID: 8, decoded: false, modelMissing: true, headerOK: false,
                                       callsign: "", sequence: 0, snrDb: 4, offsetHz: 0, hqGroups: 2, hqReceived: 0,
                                       hqIdentity: .init(receptionID: 7, pictureNumber: 1, callsign: "BX4ACP"),
                                       airtimeFactor: 1.8, radeV2SnrDb: 3.5, rgb: nil)
        rx.frames = [hqUndecoded]
        ok = ok && AppModel.reporterSpots(rx, pure: nil) == [.nbeeTV("", 0)]
        let missingModelValidHeader = DecodedFrame(modeID: 8, decoded: false, modelMissing: true, headerOK: true,
                                                   callsign: "BX4ACP", sequence: 0, snrDb: 6, offsetHz: 0,
                                                   airtimeFactor: 1.8, radeV2SnrDb: 1.25, rgb: nil)
        rx.frames = [missingModelValidHeader]
        ok = ok && AppModel.reporterSpots(rx, pure: nil) == [.nbeeTV("BX4ACP", 1.25)]
        let missingModelBadHeader = DecodedFrame(modeID: 8, decoded: false, modelMissing: true, headerOK: false,
                                                 callsign: "BX4ACP", sequence: 0, snrDb: 6, offsetHz: 0,
                                                 airtimeFactor: 1.8, radeV2SnrDb: 1.25, rgb: nil)
        rx.frames = [missingModelBadHeader]
        ok = ok && AppModel.reporterSpots(rx, pure: nil) == [.nbeeTV("", 0)]
        rx.frames = [frame]
        rx.monitoredVoice = .radeV2(0)
        ok = ok && AppModel.reporterSpots(rx, pure: nil) == [.radeV2(0)]
        rx.voiceSynced = true
        rx.inputTime = .now() - .seconds(3)
        ok = ok && AppModel.reporterSpots(rx, pure: nil).isEmpty && AppModel.reporterSpots(rx, pure: .voiceOnlyV2).isEmpty
        rx.inputTime = .now()
        rx.recording = true
        ok = ok && AppModel.reporterSpots(rx, pure: nil).isEmpty && AppModel.reporterSpots(rx, pure: .voiceOnlyV2).isEmpty
        report(name, ok, "預設關閉、預設訊息「\(defaultMessage)」、自訂與清除、語音與影像、離線錄音排除、已同步的語音 SNR 與呼號")
    }

    /// 不建立通報連線，只核對離線的模式選擇、過期條件及設定保存。
    private static func testHamDV() {
        let name = "HamDV 純語音通報"
        guard Voice.available else { return report(name, nil, "未編入語音") }
        let suite = "nbtv-hamdv-test-\(UUID())"
        guard let store = UserDefaults(suiteName: suite) else { return report(name, false, "無法建立測試設定") }
        defer { store.removePersistentDomain(forName: suite) }
        let settings = AppSettings(store: store)
        let model = AppModel(settings: settings, live: false)
        settings.callsign = "W1AW"
        settings.reporterGrid = "FN31"
        model.reporterFrequency = "7140.125"
        settings.voiceOnly = true
        settings.voiceOnlyLayout = .voiceOnlyV1
        settings.receiveMode = .automatic
        var ok = !settings.hamDVEnabled && model.hamDVRoute(receiving: true) == nil
        settings.hamDVEnabled = true
        let loaded = AppSettings(store: store)
        ok = ok && loaded.hamDVEnabled && !loaded.reporterEnabled && model.reporterActivity(receiving: true) == .off
            && model.hamDVRoute(receiving: true)?.layout == .voiceOnlyV1 && model.hamDVRoute(receiving: false) == nil
        let cases: [(ReceiveMode, VoiceLayout, Int)] = [
            (.voiceV1, .voiceOnlyV1, NBTV_REPORTER_MODE_RADEV1), (.voiceV2, .voiceOnlyV2, NBTV_REPORTER_MODE_RADEV2),
            (.noraV1, .noraV1, NBTV_REPORTER_MODE_NORA_V1), (.noraV2, .noraV2, NBTV_REPORTER_MODE_NORA_V2),
            (.mondrian, .mondrian, NBTV_REPORTER_MODE_MONDRIAN),
        ]
        for (mode, expected, code) in cases {
            settings.receiveMode = mode
            let route = model.hamDVRoute(receiving: true)
            ok = ok && route?.layout == expected && route?.layout.hamDVMode == Int32(code) && route?.activity == .receiving
        }
        settings.receiveMode = .image
        ok = ok && model.hamDVRoute(receiving: true) == nil && VoiceLayout.hfSplitV2.hamDVMode == nil
        settings.receiveMode = .automatic
        var rx = RxUpdate(voiceSynced: true, hamDVSpot: .init(layout: .noraV2, callsign: "K1ABC", snr: 0, inputTime: .now()))
        model.apply(rx)
        ok = ok && model.hamDVRoute(receiving: true)?.layout == .noraV2 && settings.voiceOnlyLayout == .voiceOnlyV1
            && model.hamDVRoute(receiving: true, now: rx.inputTime + .seconds(2))?.layout == .voiceOnlyV1
        model.apply(rx)
        model.reporterFrequency = "14236"
        model.apply(rx)  // 換頻前已排入等候的舊資料
        ok = ok && model.hamDVRoute(receiving: true)?.layout == .voiceOnlyV1
        rx = RxUpdate(voiceSynced: true, hamDVSpot: .init(layout: .noraV2, callsign: "K1ABC", snr: 0, inputTime: .now()))
        model.apply(rx)
        settings.voiceOnly = false
        ok = ok && model.hamDVRoute(receiving: true) == nil
        rx.recording = true
        model.apply(rx)
        ok = ok && model.hamDVRoute(receiving: true) == nil
        rx.recording = false
        let fresh = rx.hamDVSpot
        rx.hamDVSpot = .init(layout: .noraV2, callsign: "K1ABC", snr: 0, inputTime: .now() - .seconds(3))
        model.apply(rx)
        ok = ok && model.hamDVRoute(receiving: true) == nil
        rx.hamDVSpot = fresh
        rx.voiceSynced = false  // NORA V2 結尾才解出呼號
        model.apply(rx)
        ok = ok && model.hamDVRoute(receiving: true)?.layout == .noraV2
        settings.voiceOnly = true
        model.apply(RxUpdate(voiceSynced: true, monitoredVoice: .nbeeTV("", 2)))
        ok = ok && model.hamDVRoute(receiving: true) == nil
        model.apply(RxUpdate(synced: true))
        ok = ok && model.hamDVRoute(receiving: true) == nil
        settings.receiveMode = .voiceV1
        model.debugSetPureVoiceTransmit(layout: .mondrian, speech: [], elapsed: 1, levelDb: -12)
        let tx = model.hamDVRoute(receiving: false)
        ok = ok && tx?.activity == .transmitting && tx?.layout == .mondrian
        model.setupWizardOpen = true
        ok = ok && model.hamDVRoute(receiving: false) == nil
        model.setupWizardOpen = false
        model.reporterEditing = true
        ok = ok && model.hamDVRoute(receiving: false) == nil
        model.reporterEditing = false
        model.voiceTxOn = false
        ok = ok && model.hamDVRoute(receiving: false) == nil
        settings.hamDVEnabled = false
        ok = ok && !AppSettings(store: store).hamDVEnabled
        report(name, ok, "獨立開關、五種純語音、收發切換、自動偵測、排除分頻影像、錄音、過期資料與設定中狀態")
    }

    /// 不開 CAT 面板，不建立 Reporter 連線。只向本機模擬的 rigctld 查頻率。
    private static func testAutomaticReporterCAT(hamDV: Bool = false) {
        let name = (hamDV ? "HamDV" : "FreeDV Reporter") + " 自動帶入 CAT 頻率"
        guard Voice.available else { return report(name, nil, "未編入語音") }
        var query = 0
        guard let rig = FakeRigctld(dropFirst: 0, reply: nil, respond: { command in
            guard command == "+f" else { return "RPRT -4\n" }
            query += 1
            if query == 3 { return "RPRT -4\n" }
            if query == 5 { Thread.sleep(forTimeInterval: 0.2) }
            let hz = query == 1 ? 7_140_125 : query == 2 ? 14_236_000 : 21_340_001
            return "get_freq:\nFrequency: \(hz)\nRPRT 0\n"
        }) else { return report(name, false, "開不了假電台") }
        defer { rig.stop() }
        let settings = AppSettings(store: nil)
        settings.pttMode = .rigctld
        settings.rigHost = "127.0.0.1"
        settings.rigPort = String(rig.port)
        settings.reporterKHz = "7100"
        let model = AppModel(settings: settings, live: true)
        defer { model.shutdown() }
        let now = ProcessInfo.processInfo.systemUptime
        func tick(_ delta: Double) -> Bool { model.pollReporterCAT(now: now + delta) }
        var ok = tick(0)
        if hamDV {
            settings.receiveMode = .image
            settings.hamDVEnabled = true
        } else {
            settings.reporterEnabled = true
        }
        model.reporterSettingsOpen = true
        ok = ok && !tick(0) && !tick(0.1) && rig.commands.isEmpty
        ok = ok && !tick(1) && !tick(1) && !model.catBusy
        guard ok, Demo.wait(timeout: 3, until: { model.reporterFrequency == "7140.125" }) else {
            return report(name, false, "未自動讀取，或初次查詢未完成便使用手動頻率")
        }
        ok = tick(1) && model.reporterUsingCAT && settings.reporterKHz == "7100"
        model.reporterFrequencyFocused = true
        _ = tick(4)
        model.reporterFrequencyFocused = false
        model.txPhase = .transmitting
        _ = tick(4)
        model.txPhase = .idle
        Demo.spin(0.1)
        ok = ok && rig.commands == ["+f"]
        _ = tick(4)
        ok = ok && Demo.wait(timeout: 3) { model.reporterFrequency == "14236.000" }
        model.reporterSettingsOpen = false
        _ = tick(5)
        Demo.spin(0.1)
        ok = ok && rig.commands == ["+f", "+f"]
        if hamDV { settings.receiveMode = .automatic }
        else { settings.voiceOnly = true }
        _ = tick(6)
        ok = ok && Demo.wait(timeout: 3) { !model.reporterUsingCAT && model.reporterFrequency == "7100" }
        ok = ok && tick(7) && rig.commands == ["+f", "+f", "+f", "f"]
        _ = tick(15)
        ok = ok && Demo.wait(timeout: 3) { model.reporterFrequency == "21340.001" }
        _ = tick(18)
        ok = ok && Demo.wait(timeout: 2) { rig.commands.count == 6 }
        settings.pttMode = .none
        _ = tick(19)
        Demo.spin(0.3)
        settings.pttMode = .serial
        _ = tick(21)
        ok = ok && !model.reporterUsingCAT && model.reporterFrequency == "7100"
            && rig.commands == ["+f", "+f", "+f", "f", "+f", "+f"]
        report(name, ok, "免開面板、跟隨轉台、發射與編輯時停止查詢、手動備援、恢復、丟棄過期讀值，指令 \(rig.commands)")
    }

    /// 兩個視窗各自使用離線示範資料。尚未雙擊時不應改動任何 CAT 或通報設定。
    private static func testHamDVSpots() {
        let name = "HamDV 公開回報視窗"
        guard Voice.available else { return report(name, nil, "未編入語音") }
        let settings = AppSettings(store: nil)
        let model = AppModel(settings: settings, live: false)
        let ham = SpotFeed(source: .hamDV, demo: true)
        let spots = SpotFeed(source: .nbeeTV, demo: true)
        spots.open(model.spotLocal)
        ham.open(model.spotLocal)
        defer { spots.close(); ham.close() }
        guard let first = ham.rows.first, let active = ham.rows.first(where: { $0.indicator == .rx }),
              let idle = ham.rows.first(where: { $0.indicator == .idle && $0.snrDB != nil }) else {
            return report(name, false, "缺少示範回報")
        }
        let target = CATTarget.rigctld(host: "127.0.0.1", port: "4532")
        let selection = SpotSelection(first, index: 0, target: target)
        var ok = first.indicator == .tx && active.heard == first.callsign && active.mode == "NORA V2"
            && ham.current(selection, target: target) && !ham.current(SpotSelection(first, index: 1, target: target), target: target)
            && !ham.current(selection, target: .rigctld(host: "127.0.0.1", port: "4533"))
            && active.indicator.voiceSNR(active.snrDB, includeLast: true) == "0"
            && idle.indicator.voiceSNR(idle.snrDB, includeLast: true) == "-3"
            && idle.indicator.voiceSNR(idle.snrDB) == "—"
        var row = nbtv_spot()
        row.has_snr = 1
        row.snr_db = -4.5
        let copy = "M17".withCString { mode in
            "K1ABC".withCString { heard in
                row.mode = mode
                row.heard = heard
                return StationSpot(row)
            }
        }
        ok = ok && copy.mode == "M17" && copy.heard == "K1ABC" && copy.snrDB == -4.5 && copy.indicator == .idle
        let controller = NSHostingController(rootView: SpotWindow(feed: ham).environmentObject(model))
        for size in [CGSize(width: 850, height: 230), CGSize(width: 980, height: 390)] {
            let actual = controller.sizeThatFits(in: size)
            guard actual == size else { return report(name, false, "視窗可用 \(size)，實際版面需要 \(actual)") }
        }
        ham.close()
        ok = ok && ham.rows.isEmpty && ham.status == NBTV_REPORTER_OFF && !ham.current(selection, target: target)
            && spots.status == NBTV_REPORTER_ONLINE && !spots.rows.isEmpty && !settings.reporterEnabled && !settings.hamDVEnabled
        report(name, ok, "離線清單、視窗尺寸、獨立連線、列與電台變更保護、最近收到的呼號與 SNR")
    }

    private static func testSpotIndicators() {
        let name = "NBeeTV Spots 收訊指示與本台發射狀態"
        guard Voice.available else { return report(name, nil, "未編入語音") }
        var row = nbtv_spot()
        var valid = SpotIndicator(row) == .idle && SpotIndicator(row).voiceSNR(5) == "—"
        row.receiving = 1
        valid = valid && SpotIndicator(row) == .rx && SpotIndicator(row).voiceSNR(nil) == "—"
            && SpotIndicator(row).voiceSNR(0) == "0" && SpotIndicator(row).voiceSNR(-3) == "-3"
        row.related = 1
        valid = valid && SpotIndicator(row) == .related && SpotIndicator(row).voiceSNR(7.5) == "7.5"
        row.transmitting = 1
        valid = valid && SpotIndicator(row) == .tx && SpotIndicator(row).voiceSNR(8) == "—"

        guard let rig = FakeRigctld(dropFirst: 0, reply: nil, respond: { command in
            command == "+f" ? "get_freq:\nFrequency: 7140125\nRPRT 0\n" : "RPRT -4\n"
        }) else { return report(name, false, "開不了假電台") }
        defer { rig.stop() }
        let settings = AppSettings(store: nil)
        settings.callsign = "N0CALL"
        settings.reporterKHz = "7100"
        settings.pttMode = .rigctld
        settings.rigHost = "127.0.0.1"
        settings.rigPort = String(rig.port)
        let model = AppModel(settings: settings, live: true)
        defer { model.shutdown() }
        let now = ProcessInfo.processInfo.systemUptime
        valid = valid && model.pollReporterCAT(now: now) && rig.commands.isEmpty
        model.openSpotSources.insert(.nbeeTV)
        model.pollReporterCAT(now: now)
        model.pollReporterCAT(now: now + 1)
        guard Demo.wait(timeout: 3, until: { model.spotLocal.hz == 7_140_125 }) else {
            return report(name, false, "未啟用公開通報時，Spots 沒有帶入 CAT 頻率")
        }
        model.txPhase = .starting
        valid = valid && !model.spotLocal.transmitting
        model.txPhase = .transmitting
        model.pollReporterCAT(now: now + 5)
        valid = valid && model.spotLocal == SpotLocal(transmitting: true, hz: 7_140_125, callsign: "N0CALL")
        model.txPhase = .stopping
        valid = valid && model.spotLocal.transmitting
        model.txPhase = .idle
        valid = valid && !model.spotLocal.transmitting && model.reporterActivity(receiving: true) == .off
        model.openSpotSources.insert(.hamDV)
        model.openSpotSources.remove(.nbeeTV)
        model.pollReporterCAT(now: now + 6)
        valid = valid && model.spotsOpen && model.spotLocal.hz == 7_140_125 && Demo.wait(timeout: 3) { rig.commands.count == 2 }
        model.openSpotSources.remove(.hamDV)
        model.pollReporterCAT(now: now + 7)
        valid = valid && !model.spotsOpen && model.spotLocal.hz == 7_100_000 && rig.commands == ["+f", "+f"]
            && !settings.reporterEnabled && !settings.hamDVEnabled
        report(name, valid, "灰點、RX、綠點、TX、對方的語音 SNR、兩個視窗獨立開關、未公開通報時的 CAT 頻率和手動備援")
    }

    /// 整條雙擊調頻路徑只接本機的假 rigctld，不開啟公開通報或瀏覽連線。
    private static func testSpotTuning(_ source: SpotSource) {
        let name = source.title + " 雙擊調頻"
        guard Voice.available else { return report(name, nil, "未編入語音") }
        var hz = 7_100_000, writable = false, transmitting = false
        guard let rig = FakeRigctld(dropFirst: 0, reply: nil, respond: { command in
            switch command {
            case "+1":
                return "dump_caps:\nCaps dump for model: 3073\nCan get Frequency: Y\n" +
                    "Can set Frequency: \(writable ? "Y" : "N")\nCan get PTT: Y\nRPRT 0\n"
            case "+f": return "get_freq:\nFrequency: \(hz)\nRPRT 0\n"
            case "+m": return "get_mode:\nMode: PKTUSB\nPassband: 2800\nRPRT 0\n"
            case "+t": return "get_ptt:\nPTT: \(transmitting ? 1 : 0)\nRPRT 0\n"
            case "+F 7140125":
                hz = 7_140_125
                return "set_freq: \(hz)\nRPRT 0\n"
            default: return "RPRT -4\n"
            }
        }) else { return report(name, false, "開不了假電台") }
        defer { rig.stop() }
        let settings = AppSettings(store: nil)
        settings.rigHost = "127.0.0.1"
        settings.rigPort = String(rig.port)
        let model = AppModel(settings: settings, live: true)
        defer { model.shutdown() }
        let feed = SpotFeed(source: source, demo: true)
        feed.open(model.spotLocal)
        defer { feed.close() }
        guard let station = feed.rows.first, station.hz == 7_140_125 else { return report(name, false, "缺少示範回報") }
        let target = CATTarget.rigctld(host: "127.0.0.1", port: settings.rigPort)
        var reply: CATReply?
        func tune(_ row: StationSpot? = nil, index: Int = 0) {
            reply = nil
            let selection = SpotSelection(row ?? station, index: index, target: target)
            model.tuneSpot(selection, in: feed) { reply = $0 }
        }
        func finished() -> Bool { Demo.wait(timeout: 12) { !model.catBusy && reply != nil } }
        settings.pttMode = .none
        tune()
        settings.pttMode = .rigctld
        model.txPhase = .transmitting
        tune()
        model.txPhase = .idle
        model.reporterEditing = true
        tune()
        model.reporterEditing = false
        tune(index: 1)
        for staleHz: Int64 in [0, 14_236_000] {
            tune(StationSpot(id: station.id, callsign: station.callsign, grid: station.grid, hz: staleHz,
                             indicator: .tx, snrDB: nil, message: ""))
        }
        var valid = !model.catBusy && rig.connections == 0
        tune() // 唯讀電台
        valid = finished() && reply?.state == nil && valid
        writable = true
        tune()
        feed.close()   // 第一輪能力讀取尚未完成，清單已關閉
        valid = finished() && reply?.state == nil && valid
        feed.open(model.spotLocal)
        tune()
        settings.rigHost = "localhost"   // 非同步查詢期間切換電台，不採用先前電台回覆
        valid = Demo.wait(timeout: 12) { !model.catBusy } && reply == nil && valid
        settings.rigHost = "127.0.0.1"
        transmitting = true
        tune() // 電台由外部按住 PTT
        valid = finished() && reply?.state == nil && valid
        valid = valid && rig.commands.contains("+t") && !rig.commands.contains("+F 7140125")
        transmitting = false
        tune()
        valid = finished() && reply?.state?.hz == 7_140_125 && valid
        tune() // 已經在該頻率，讀回即可
        valid = finished() && reply?.state?.hz == 7_140_125 && valid
        valid = valid && !settings.reporterEnabled && !settings.hamDVEnabled
            && rig.commands.filter { !["+1", "+f", "+m", "+t"].contains($0) } == ["+F 7140125"]
        report(name, valid, "免公開通報、VOX、發射、唯讀、換台及過期資料保護、僅調頻並讀回 7140.125 kHz")
    }

    private static func testCATControl() {
        let name = "CAT 頻率與模式"
        var hz = 7_100_000, mode = "USB"
        guard let fake = FakeRigctld(dropFirst: 0, reply: nil, respond: { command in
            switch command {
            case "+1":
                return "dump_caps:\nCaps dump for model: 3073\nCan get Frequency: Y\nCan set Frequency: Y\n" +
                    "Can get Mode: Y\nCan set Mode: Y\nMode list: USB LSB FM PKTUSB PKTFM\nCan get PTT: Y\nRPRT 0\n"
            case "+f": return "get_freq:\nFrequency: \(hz)\nRPRT 0\n"
            case "+m": return "get_mode:\nMode: \(mode)\nPassband: 2800\nRPRT 0\n"
            case "+t": return "get_ptt:\nPTT: 0\nRPRT 0\n"
            case "+F 7128005":
                hz = 7_128_005
                return "set_freq: \(hz)\nRPRT 0\n"
            case "+M PKTUSB 0", "+M PKTFM 0":
                mode = command == "+M PKTUSB 0" ? "PKTUSB" : "PKTFM"
                return "set_mode: \(mode) 0\nRPRT 0\n"
            default: return "RPRT -4\n"
            }
        }) else { report(name, false, "開不了假電台"); return }
        defer { fake.stop() }
        let settings = AppSettings(store: nil)
        let model = AppModel(settings: settings, live: true)
        defer { model.shutdown() }
        var valid = true
        for manual in [PTTMode.none, .serial] {
            settings.pttMode = manual
            valid = valid && !settings.pttMode.usesCAT && !model.canControlCAT && CATTarget(settings) == nil
        }
        settings.pttMode = .cat
        valid = valid && settings.pttMode.usesCAT
        settings.pttMode = .rigctld
        settings.rigHost = "127.0.0.1"
        settings.rigPort = String(fake.port)
        guard settings.pttMode.usesCAT, let target = CATTarget(settings) else { report(name, false, "無法設定 rigctld"); return }
        settings.reporterEnabled = true
        model.reporterFrequency = "7140"
        var reply: CATReply?
        func finished() -> Bool { Demo.wait(timeout: 12) { !model.catBusy } }
        model.setScheduleArmed(true)
        model.runCAT(target) { reply = $0 }
        valid = valid && !model.catBusy && fake.connections == 0
        model.setScheduleArmed(false)
        model.runCAT(target) { reply = $0 }
        model.testPTT()
        model.setScheduleArmed(true)
        valid = valid && model.catBusy && !model.canTransmit && !model.canOpenSetup && !model.canTestPTT &&
            !model.pttTesting && !model.scheduleArmed && model.busyForUpdate
        guard finished(), let initial = reply?.state, initial.hz == 7_100_000, initial.width == 2800,
              Int(initial.mode) == NBTV_CAT_USB, Int(initial.modes) == NBTV_CAT_PKTUSB | NBTV_CAT_PKTFM,
              CATTarget.modes == [NBTV_CAT_PKTUSB, NBTV_CAT_PKTFM] else {
            report(name, false, "讀取與能力偵測失敗"); return
        }
        valid = valid && model.reporterUsingCAT && model.reporterFrequency == "7100.000"
        model.reporterFrequency = "7120"
        valid = valid && !model.reporterUsingCAT && model.reporterFrequency == "7120"
        for readOnly in [NBTV_CAT_USB, NBTV_CAT_FM] {
            model.runCAT(target, previous: initial, mode: readOnly) { reply = $0 }
            valid = valid && !model.catBusy
        }
        model.runCAT(target, previous: initial, hz: nbtv_cat_parse_khz("7128.005")) { reply = $0 }
        guard finished(), let tuned = reply?.state, CATTarget.kHz(tuned.hz) == "7128.005",
              Int(tuned.mode) == NBTV_CAT_USB else {
            report(name, false, "調頻或讀回失敗"); return
        }
        valid = valid && model.reporterUsingCAT && model.reporterFrequency == "7128.005"
        model.runCAT(target, previous: tuned, mode: NBTV_CAT_PKTUSB) { reply = $0 }
        guard finished(), let changed = reply?.state, Int(changed.mode) == NBTV_CAT_PKTUSB else {
            report(name, false, "模式切換或讀回失敗"); return
        }
        model.runCAT(target, previous: changed, mode: NBTV_CAT_PKTFM) { reply = $0 }
        guard finished(), let fm = reply?.state, Int(fm.mode) == NBTV_CAT_PKTFM else {
            report(name, false, "FM-D 切換或讀回失敗"); return
        }
        settings.pttMode = .none
        valid = valid && !model.reporterUsingCAT && model.reporterFrequency == "7120"
        model.runCAT(target, previous: fm, hz: 7_128_006) { reply = $0 }
        valid = valid && !settings.pttMode.usesCAT && !model.canControlCAT && !model.catBusy &&
            fake.commands.filter { !["+1", "+f", "+m", "+t"].contains($0) }
            == ["+F 7128005", "+M PKTUSB 0", "+M PKTFM 0"]
        report(name, valid, "VOX 與 RTS／DTR 隱藏 CAT、調頻至 1 Hz、USB 與 FM 唯讀、USB-D 與 FM-D 切換、過期設定與 PTT 互斥")

        let smart = "SmartSDR for Mac 的 FLEX-6600"
        var flexHz = 14_236_000
        guard let flex = FakeRigctld(dropFirst: 0, reply: nil, respond: { command in
            switch command {
            case "+1":
                return "dump_caps:\nCaps dump for model: 2\nModel name:\tFLEX-6600\n" +
                    "Mfg name:\tSmartSDR for Mac — Common Radio Interface\nReceiver:\tA\n" +
                    "Mode list:\tAM CW USB LSB RTTY FM PKTLSB PKTUSB PKTFM SAM FMN PKTAM\nRPRT 0\n"
            case "+f": return "get_freq:\nFrequency: \(flexHz)\nRPRT 0\n"
            case "+m": return "get_mode:\nMode: PKTUSB\nPassband: 3094\nRPRT 0\n"
            case "+t": return "get_ptt:\nPTT: 0\nRPRT 0\n"
            case "+F 14236005":
                flexHz = 14_236_005
                return "RPRT 0\n"
            default: return "RPRT -4\n"
            }
        }) else { report(smart, false, "開不了假電台"); return }
        defer { flex.stop() }
        settings.rigPort = String(flex.port)
        settings.pttMode = .rigctld
        guard let link = CATTarget(settings) else { report(smart, false, "無法設定 rigctld"); return }
        // 實際掛上 SwiftUI 面板。開啟和重開各讀一次，重畫不重讀，也不送出寫入指令。
        func openPanel() -> Bool {
            let before = flex.commands.count
            let host = NSHostingView(rootView: CATPanel(target: link).environmentObject(model))
            let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 370, height: 410),
                                  styleMask: .borderless, backing: .buffered, defer: false)
            window.contentView = host
            defer { window.contentView = nil }
            host.layoutSubtreeIfNeeded()
            guard Demo.wait(timeout: 5, until: { flex.commands.count > before && !model.catBusy }) else { return false }
            model.objectWillChange.send()
            Demo.spin(0.1)
            host.layoutSubtreeIfNeeded()
            return !model.catBusy && Array(flex.commands.dropFirst(before)) == ["+1", "+f", "+m"]
        }
        report("CAT 面板自動讀取", openPanel() && openPanel(), "每次開啟讀取一次，重畫不重送")
        reply = nil
        model.runCAT(link) { reply = $0 }
        guard finished(), let slice = reply?.state, slice.receiver == Int32(UInt8(ascii: "A")), slice.can_set_freq != 0,
              Int(slice.modes) == NBTV_CAT_PKTUSB | NBTV_CAT_PKTFM else {
            report(smart, false, "沒有辨識出 Slice A 或數據模式"); return
        }
        model.runCAT(link, previous: slice, hz: 14_236_005) { reply = $0 }
        let verified = finished() && reply?.state?.hz == 14_236_005 && reply?.state?.receiver == slice.receiver &&
            flex.commands.filter { !["+1", "+f", "+m"].contains($0) } == ["+t", "+F 14236005"]
        report(smart, verified, "模擬 Slice A、寫入前確認 PTT、調頻後讀回驗證")
    }

    private static func testCATPulse() {
        var problems: [String] = []
        for scenario in ["success", "press-error", "release-error", "retry", "shutdown"] {
            var firstRelease = true
            guard let fake = FakeRigctld(dropFirst: 0, reply: nil, respond: { command in
                if scenario == "retry", command == "T 0", firstRelease {
                    firstRelease = false
                    return "RPRT -5\n"
                }
                return (scenario == "press-error" && command == "T 1") || (scenario == "release-error" && command == "T 0")
                    ? "RPRT -5\n" : "RPRT 0\n"
            }) else { report("設定裡測試 CAT PTT", false, "開不了假電台"); return }
            defer { fake.stop() }
            let settings = AppSettings(store: nil)
            settings.callsign = "N0CALL"
            settings.rigHost = "127.0.0.1"
            settings.rigPort = String(fake.port)
            let model = AppModel(settings: settings, live: true)
            settings.pttMode = .none
            model.testPTT()
            if model.pttTesting { problems.append("VOX 也按了 PTT") }
            settings.pttMode = .rigctld
            model.setScheduleArmed(true)
            model.testPTT()
            if model.pttTesting { problems.append("排程中仍允許測試") }
            model.setScheduleArmed(false)
            let started = ProcessInfo.processInfo.systemUptime
            model.testPTT()
            model.testPTT()
            model.startTransmit()
            if !model.pttTesting || model.txPhase != .idle { problems.append("重按測試或手動發射未隔離") }
            if !model.busyForUpdate { problems.append("測試期間仍允許更新重啟") }
            if scenario == "shutdown" {
                if !Demo.wait(timeout: 2, until: { fake.commands == ["T 1"] }) { problems.append("沒按下就結束") }
                model.shutdown()
                if fake.commands.last != "T 0" { problems.append("結束時沒有等放開") }
            }
            if !Demo.wait(timeout: 3, until: { !model.pttTesting }) { problems.append("測試沒有結束") }
            var commands = scenario == "release-error" || scenario == "retry" ? ["T 1", "T 0", "T 0"] : ["T 1", "T 0"]
            if scenario == "release-error" {
                // 放開兩次都失敗：看門的程序留著，驅動不用了之後由它接著送（它送的是「T 0」加上掛斷用的「q」，見 PTTWatchdog；
                // 假電台對這一筆回 RPRT 0，所以它送一次就停）
                commands.append("T 0\nq")
                if !Demo.wait(timeout: 6, until: { fake.commands.count >= commands.count }) { problems.append("放開失敗之後，看門的程序沒有接著送「T 0」") }
            }
            Demo.spin(0.3)
            if fake.commands != commands { problems.append("\(scenario) 的指令為 \(fake.commands)") }
            switch scenario {
            case "success", "retry":
                if model.pttTestStatus != L("CAT PTT 測試成功，已放開") || ProcessInfo.processInfo.systemUptime - started < 0.49 {
                    problems.append("沒有保持半秒或沒有成功回報")
                }
            case "shutdown":
                if model.pttTestStatus != L("測試已取消") { problems.append("關閉未回報取消") }
            default:
                if model.pttTestStatus?.contains("RPRT -5") != true { problems.append("沒有顯示電台錯誤") }
                if (model.pttWarning != nil) != (scenario == "release-error") { problems.append("放開警告不符") }
            }
        }
        if Hamlib.isInstalled {
            let settings = AppSettings(store: nil)
            settings.pttMode = .cat
            settings.rigModel = 1   // Hamlib Dummy，無序列埠
            settings.serialPort = ""
            let model = AppModel(settings: settings, live: true)
            model.testPTT()
            if !Demo.wait(timeout: 10, until: { !model.pttTesting }) || model.pttTestStatus != L("CAT PTT 測試成功，已放開") {
                problems.append("Hamlib 內建假電台測試失敗")
            }
        }
        report("設定裡測試 CAT PTT", problems.isEmpty, problems.isEmpty ? "本機假電台驗證半秒脈衝、重按與發射互斥、錯誤與關閉時放開" : problems.joined(separator: "；"))
    }

    /// 用電台的 CAT 指令控制 PTT：型號清單與序列埠規格的拆法、交給 rigctld 的參數，以及整個流程——
    /// 按下時自己開一個 rigctld、送「T 1」，放開時送「T 0」再把它結束。用的是 Hamlib 不接電台的示範機（型號 1），
    /// rigctld 只聽本機的一個臨時連接埠，不碰任何序列埠。另外檢查看門的程序：app 突然不在了，它要替我們放開 PTT、結束 rigctld。
    private static func testHamlib() {
        // 1. 不需要裝 Hamlib 的部分：文字的拆法與參數
        func pad(_ text: String, _ width: Int) -> String { text + String(repeating: " ", count: max(1, width - text.count)) }
        func row(_ id: String, _ fields: [String]) -> String {
            String(repeating: " ", count: 6 - id.count) + id + "  " + pad(fields[0], 23) + pad(fields[1], 24) + pad(fields[2], 16) + pad(fields[3], 12) + fields[4]
        }
        let listing = [
            row("Rig #", ["Mfg", "Model", "Version", "Status", "Macro"]),
            row("1", ["Hamlib", "Dummy", "20240709.0", "Stable", "RIG_MODEL_DUMMY"]),
            row("2", ["Hamlib", "NET rigctl", "20250211.0", "Stable", "RIG_MODEL_NETRIGCTL"]),
            row("2014", ["Kenwood", "TS-2000", "20250515.2", "Stable", "RIG_MODEL_TS2000"]),
            row("3073", ["Icom", "IC-7300", "20250517.14", "Stable", "RIG_MODEL_IC7300"]),
            row("3093", ["Icom", "ID-52A/E PLUS", "20250517.0", "Beta", "RIG_MODEL_ID52PLUS"]),
            row("9001", ["Example", "A Model Name Longer Than Its Column", "1.0", "Alpha", "RIG_MODEL_LONG"]),
        ].joined(separator: "\n")
        let parsed = Hamlib.parseModels(listing)
        var problems: [String] = []
        let wanted = [Hamlib.Model(id: 1, manufacturer: "Hamlib", name: "Dummy"), Hamlib.Model(id: 2, manufacturer: "Hamlib", name: "NET rigctl"),
                      Hamlib.Model(id: 2014, manufacturer: "Kenwood", name: "TS-2000"), Hamlib.Model(id: 3073, manufacturer: "Icom", name: "IC-7300"),
                      Hamlib.Model(id: 3093, manufacturer: "Icom", name: "ID-52A/E PLUS"),
                      Hamlib.Model(id: 9001, manufacturer: "Example", name: "A Model Name Longer Than Its Column")]
        if parsed != wanted { problems.append("型號清單拆成 \(parsed.map { "\($0.id):\($0.manufacturer)/\($0.name)" })") }
        let plain = Hamlib.parseSerialCaps("Model name:\tIC-7300\nSerial speed: 4800..115200 baud, 8N1, ctrl=NONE\nWrite delay: 0ms")
        let handshake = Hamlib.parseSerialCaps("Serial speed: 1200..115200 baud, 8N1, ctrl=CTS/RTS")
        if plain != Hamlib.SerialCaps(minBaud: 4800, maxBaud: 115200, hardwareHandshake: false)
            || handshake != Hamlib.SerialCaps(minBaud: 1200, maxBaud: 115200, hardwareHandshake: true)
            || Hamlib.parseSerialCaps("Port type:\tNone") != nil {
            problems.append("序列埠規格拆錯了")
        }
        let arguments = HamlibPTT.arguments(model: 3073, port: "/dev/cu.example", baud: 19200, tcpPort: 4599, caps: plain)
        if arguments != ["-m", "3073", "-T", "127.0.0.1", "-t", "4599", "-r", "/dev/cu.example", "-s", "19200", "-C", "rts_state=OFF,dtr_state=OFF"] {
            problems.append("rigctld 的參數是 \(arguments)")
        }
        // 預設的速率不指定；要用 RTS／CTS 流量控制的型號，RTS 不去指定；不走序列埠的型號不設定控制線
        if HamlibPTT.arguments(model: 2014, port: "/dev/cu.example", baud: 0, tcpPort: 4599, caps: handshake)
            != ["-m", "2014", "-T", "127.0.0.1", "-t", "4599", "-r", "/dev/cu.example", "-C", "dtr_state=OFF"]
            || HamlibPTT.arguments(model: 1, port: "", baud: 0, tcpPort: 4599, caps: nil) != ["-m", "1", "-T", "127.0.0.1", "-t", "4599"] {
            problems.append("預設速率、流量控制或示範機的參數不對")
        }
        let failure = "rig_open: error = yaesu: initrigs4_yaesu called\nserial_open: Unable to open /dev/cu.example - No such file or directory\n"
            + "rig.c(1284):rig_open returning2(-6) IO error\n\nIO error\n"
        if HamlibPTT.openFailureReason(in: failure) != "Unable to open /dev/cu.example - No such file or directory"
            || HamlibPTT.openFailureReason(in: "rig_open: error = x\nrig.c(1284):rig_open returning2(-5) Communication timed out\n") != "Communication timed out"
            || HamlibPTT.openFailureReason(in: "Opened rig model 1, 'Dummy'\n") != nil {
            problems.append("rigctld 的錯誤訊息判斷錯了")
        }
        // 送指令的重試（對著假的 rigctld）：剛啟動的 rigctld 偶爾會把頭幾條連線直接掛斷，要再試才送得到；
        // 連上了卻一直沒有回覆的（電台沒有回應）不再試，等到逾時就回報；一直被掛斷的試到期限為止
        let retriesBefore = HamlibPTT.retries
        if let flaky = FakeRigctld(dropFirst: 2, reply: "RPRT 0\n") {
            let reply = try? HamlibPTT.request("T 1", port: flaky.port, timeoutSeconds: 3, retryUntil: Date().addingTimeInterval(2))
            if reply?.contains("RPRT 0") != true || flaky.connections != 3 || HamlibPTT.retries - retriesBefore != 2 {
                problems.append("頭兩條連線被掛斷時：回覆 \(reply ?? "無")、連了 \(flaky.connections) 次、重試 \(HamlibPTT.retries - retriesBefore) 次")
            }
            flaky.stop()
        } else {
            problems.append("假的 rigctld 開不起來")
        }
        if let silent = FakeRigctld(dropFirst: 0, reply: nil) {
            let began = Date()
            do {
                _ = try HamlibPTT.request("T 1", port: silent.port, timeoutSeconds: 1, retryUntil: Date().addingTimeInterval(5))
                problems.append("對方一直不回覆也當成成功")
            } catch {
                let spent = Date().timeIntervalSince(began)
                if (error as? PTTError)?.timedOut != true || spent < 0.9 || spent > 1.8 || silent.connections != 1 {
                    problems.append(String(format: "對方不回覆時等了 %.1f 秒、連了 %d 次", spent, silent.connections))
                }
            }
            silent.stop()
        }
        if let dead = FakeRigctld(dropFirst: 1000, reply: "RPRT 0\n") {
            let began = Date()
            do {
                _ = try HamlibPTT.request("T 0", port: dead.port, timeoutSeconds: 3, retryUntil: Date().addingTimeInterval(0.5))
                problems.append("連線一直被掛斷也當成成功")
            } catch {
                let spent = Date().timeIntervalSince(began)
                if (error as? PTTError)?.timedOut != false || spent < 0.4 || spent > 1.2 || dead.connections < 3 {
                    problems.append(String(format: "連線一直被掛斷時試了 %.1f 秒、連了 %d 次", spent, dead.connections))
                }
            }
            dead.stop()
        }
        // 按下失敗時補送放開：「T 1」沒有得到確認（電台回報失敗，或一直沒回覆），指令卻可能已經到了電台，
        // 所以回報失敗之前要補送一次「T 0」；補送的有成功就不必警告，沒成功的話錯誤上要標著「PTT 可能還按著」
        func pressFailure(_ label: String, t1: String?, t0: String?, expectKeyed: Bool, seconds: ClosedRange<Double>) {
            guard let fake = FakeRigctld(dropFirst: 0, reply: nil, respond: { $0 == "T 1" ? t1 : t0 }) else {
                problems.append("假的 rigctld 開不起來")
                return
            }
            defer { fake.stop() }
            let began = Date()
            do {
                try HamlibPTT.press(port: fake.port)
                problems.append("\(label)：按下失敗卻當成成功")
            } catch {
                let spent = Date().timeIntervalSince(began)
                if fake.commands != ["T 1", "T 0"] { problems.append("\(label)：送出的指令是 \(fake.commands)，應該是 T 1 之後補送 T 0") }
                if (error as? PTTError)?.mayBeKeyed != expectKeyed { problems.append("\(label)：「PTT 可能還按著」的標記不對") }
                if !seconds.contains(spent) { problems.append(String(format: "%@：花了 %.1f 秒", label, spent)) }
            }
        }
        pressFailure("電台回報失敗、補送的放開成功", t1: "RPRT -5\n", t0: "RPRT 0\n", expectKeyed: false, seconds: 0...1)
        pressFailure("電台回報失敗、補送的放開也失敗", t1: "RPRT -5\n", t0: "RPRT -5\n", expectKeyed: true, seconds: 0...1)
        pressFailure("按下沒有回覆、補送的放開成功", t1: nil, t0: "RPRT 0\n", expectKeyed: false, seconds: 2.8...4)
        pressFailure("按下與補送的放開都沒有回覆", t1: nil, t0: nil, expectKeyed: true, seconds: 3.8...5.5)
        // 連線一直被掛斷：指令根本沒有送到，不必警告
        if let dead = FakeRigctld(dropFirst: 1000, reply: "RPRT 0\n") {
            do {
                try HamlibPTT.press(port: dead.port)
                problems.append("連線一直被掛斷卻按下成功")
            } catch {
                if (error as? PTTError)?.mayBeKeyed != false { problems.append("連線一直被掛斷（指令沒送到）卻標著「PTT 可能還按著」") }
            }
            dead.stop()
        }
        // 放開失敗時最後再補送一次：第二次成功就算放開了；兩次都失敗要標著「PTT 可能還按著」
        var releaseReplies = ["RPRT -5\n", "RPRT 0\n"]
        let replyLock = NSLock()
        if let fake = FakeRigctld(dropFirst: 0, reply: nil, respond: { _ in
            replyLock.lock()
            defer { replyLock.unlock() }
            return releaseReplies.isEmpty ? "RPRT 0\n" : releaseReplies.removeFirst()
        }) {
            do {
                try HamlibPTT.release(port: fake.port)
                if fake.commands != ["T 0", "T 0"] { problems.append("放開第一次失敗時：送出的指令是 \(fake.commands)，應該再補送一次 T 0") }
            } catch {
                problems.append("放開第二次成功了卻回報失敗：\(error.localizedDescription)")
            }
            fake.stop()
        }
        if let fake = FakeRigctld(dropFirst: 0, reply: nil, respond: { _ in "RPRT -5\n" }) {
            do {
                try HamlibPTT.release(port: fake.port)
                problems.append("放開兩次都失敗卻當成成功")
            } catch {
                if (error as? PTTError)?.mayBeKeyed != true || fake.commands != ["T 0", "T 0"] {
                    problems.append("放開兩次都失敗時：指令 \(fake.commands)、「PTT 可能還按著」的標記 \((error as? PTTError)?.mayBeKeyed == true)")
                }
            }
            fake.stop()
        }
        // 還沒選型號：不用啟動任何東西就知道
        do {
            try HamlibPTT(model: 0, port: "", baud: 0).key(true)
            problems.append("沒有選電台型號也按下了 PTT")
        } catch {
            if !error.localizedDescription.contains("型號") { problems.append("沒有選型號時的訊息是「\(error.localizedDescription)」") }
        }
        report("CAT 指令的 PTT：型號清單、序列埠規格與參數", problems.isEmpty,
               problems.isEmpty ? "清單 \(parsed.count) 個型號（含名稱有空白、比欄位長的）；速率與控制線的參數正確；"
                   + "連線被掛斷會再試（頭兩次被掛斷、第三次送到），對方不回覆則等到逾時就回報；"
                   + "按下失敗會補送放開、放開失敗會再補送一次，還是不行的標著「PTT 可能還按著」" : problems.joined(separator: "；"))

        // 2. 需要這台電腦上的 Hamlib
        let name = "CAT 指令的 PTT：經 Hamlib 按下與放開（不接電台的示範機）"
        guard let rigctld = Hamlib.rigctld, Hamlib.rigctl != nil else {
            report(name, nil, "這台電腦沒有裝 Hamlib（找不到 rigctld）")
            return
        }
        problems = []
        let models = Hamlib.models()
        let groups = Hamlib.modelsByManufacturer()
        if models.count < 100 || !models.contains(Hamlib.Model(id: 1, manufacturer: "Hamlib", name: "Dummy"))
            || !groups.contains(where: { $0.manufacturer == "Icom" && $0.models.count > 20 }) || groups.map(\.models.count).reduce(0, +) != models.count {
            problems.append("Hamlib 的型號清單只有 \(models.count) 個，或裡面沒有該有的型號")
        }
        if Hamlib.serialCaps(model: 1) != nil { problems.append("示範機不走序列埠，卻有序列埠規格") }
        // 設定裡的型號選單：真的做成系統的選單（不跳出來），每個廠牌一個子選單、每個型號一列；
        // 目前選的型號與它的廠牌打勾；選一列（照系統選單送動作的方式）就回報那個型號
        var picked: Hamlib.Model?
        let menu = makePopupMenu(SettingsView.rigModelItems(selected: 3073) { picked = $0 })
        let leaves = menu.items.flatMap { $0.submenu?.items ?? [] }
        let checkedGroups = menu.items.filter { $0.state == .on }.map(\.title), checkedModels = leaves.filter { $0.state == .on }.map(\.title)
        if menu.items.count != groups.count || leaves.count != models.count || menu.items.contains(where: { $0.submenu == nil }) {
            problems.append("型號選單有 \(menu.items.count) 個廠牌、\(leaves.count) 個型號，應該是 \(groups.count) 個、\(models.count) 個")
        }
        if checkedGroups != ["Icom"] || checkedModels != ["IC-7300"] { problems.append("型號選單打勾的是 \(checkedGroups)、\(checkedModels)") }
        if let item = menu.items.first(where: { $0.title == "Kenwood" })?.submenu?.items.first(where: { $0.title == "TS-2000" }), let action = item.action {
            _ = NSApp.sendAction(action, to: item.target, from: item)
            if picked != Hamlib.Model(id: 2014, manufacturer: "Kenwood", name: "TS-2000") { problems.append("在選單裡選 Kenwood TS-2000，回報的是 \(picked?.title ?? "無")") }
        } else {
            problems.append("型號選單裡找不到 Kenwood TS-2000")
        }
        if makePopupMenu([], emptyTitle: "（空的）").items.map(\.title) != ["（空的）"] { problems.append("沒有項目的選單不對") }
        func query(_ port: Int) -> String {
            ((try? RigctldPTT(host: "127.0.0.1", port: String(port)).send(command: "t\n")) ?? "?").trimmingCharacters(in: .whitespacesAndNewlines)
        }
        // 按下：rigctld 起來了，PTT 是按下的；放開：PTT 放開，rigctld 也結束了
        var startup = 0.0
        let ptt = HamlibPTT(model: 1, port: "", baud: 0)
        do {
            let began = Date()
            try ptt.key(true)
            startup = Date().timeIntervalSince(began)
            guard let port = ptt.tcpPort else { throw PTTError(message: "按下之後不知道 rigctld 聽哪個連接埠") }
            if query(port) != "1" { problems.append("按下之後查詢 PTT 得到 \(query(port))") }
            try ptt.key(false)
            if ptt.tcpPort != nil || Demo.wait(timeout: 2, until: { !HamlibPTT.canConnect(port) }) == false { problems.append("放開之後 rigctld 還在") }
            try ptt.key(false)   // 再放開一次不能出錯
        } catch {
            problems.append("按下或放開失敗：\(error.localizedDescription)")
        }
        // 連續按下、放開幾次：rigctld 剛啟動的頭一瞬間偶爾（約一成）會把第一個指令的連線掛斷，要重試才按得下去，不能因此發射失敗。
        // 開發用：NBTV_SELFTEST_PTT_CYCLES=<次數> 多跑幾次（預設 4 次，每次約半秒）
        let cycles = ProcessInfo.processInfo.environment["NBTV_SELFTEST_PTT_CYCLES"].flatMap { Int($0) } ?? 4
        let cycleRetriesBefore = HamlibPTT.retries
        var cycleFailures = 0
        for _ in 0..<cycles {
            let driver = HamlibPTT(model: 1, port: "", baud: 0)
            do {
                try driver.key(true)
                if let port = driver.tcpPort, query(port) != "1" { cycleFailures += 1 }
                try driver.key(false)
            } catch {
                cycleFailures += 1
                try? driver.key(false)
            }
        }
        if cycleFailures > 0 { problems.append("連續按下、放開 \(cycles) 次，有 \(cycleFailures) 次失敗") }
        let retried = HamlibPTT.retries - cycleRetriesBefore
        // 序列埠打不開（不存在的裝置）：很快就回報原因，rigctld 不會留著。用的是需要序列埠的型號（Yaesu FT-857）
        var failureText = ""
        let broken = HamlibPTT(model: 1022, port: "/dev/cu.nbtv-selftest-nonexistent", baud: 9600)
        let began = Date()
        do {
            try broken.key(true)
            problems.append("序列埠不存在也按下了 PTT")
            try? broken.key(false)
        } catch {
            failureText = error.localizedDescription
            let spent = Date().timeIntervalSince(began)
            if !failureText.contains("開不了電台") || !failureText.contains("Unable to open") || spent > 8 || broken.tcpPort != nil {
                problems.append(String(format: "序列埠不存在時過了 %.1f 秒才回報「%@」", spent, failureText))
            }
        }
        do {
            try HamlibPTT(model: 1022, port: "", baud: 0).key(true)
            problems.append("沒有選序列埠也按下了 PTT")
        } catch {
            if !error.localizedDescription.contains("序列埠") { problems.append("沒有選序列埠時的訊息是「\(error.localizedDescription)」") }
        }

        // 看門的程序（一）：按下之後 app 突然不在了（這裡只放掉它手上的管線）——rigctld 要被結束
        let abandoned = HamlibPTT(model: 1, port: "", baud: 0)
        do {
            try abandoned.key(true)
            guard let port = abandoned.tcpPort else { throw PTTError(message: "不知道連接埠") }
            abandoned.debugAbandon()
            if !Demo.wait(timeout: 6, until: { !HamlibPTT.canConnect(port) }) { problems.append("app 不在了之後 rigctld 沒有被結束") }
        } catch {
            problems.append("看門程序的測試沒有跑起來：\(error.localizedDescription)")
        }
        // 看門的程序（二）：結束之前有沒有先放開 PTT。另外開一個不會被它結束的 rigctld 來看：
        // 讓看門的去結束一個不相干的 sleep，rigctld 留著，之後查得到 PTT 已經是放開的
        if let port = HamlibPTT.freePort() {
            let daemon = Process(), sleeper = Process()
            daemon.executableURL = URL(fileURLWithPath: rigctld)
            daemon.arguments = ["-m", "1", "-T", "127.0.0.1", "-t", String(port)]
            daemon.standardOutput = FileHandle.nullDevice
            daemon.standardError = FileHandle.nullDevice
            sleeper.executableURL = URL(fileURLWithPath: "/bin/sleep")
            sleeper.arguments = ["30"]
            do {
                try daemon.run()
                try sleeper.run()
                defer {
                    // 等它真的結束再往下走：測試跑完之後不留任何還在收尾的 rigctld
                    daemon.terminate()
                    daemon.waitUntilExit()
                    if sleeper.isRunning { sleeper.terminate() }
                }
                // rigctld 剛起來的頭一瞬間偶爾會把連線掛斷（app 自己的 HamlibPTT 也因此會重試）：按到成功為止
                guard Demo.wait(timeout: 5, until: { HamlibPTT.canConnect(port) }),
                      Demo.wait(timeout: 3, until: { (try? RigctldPTT(host: "127.0.0.1", port: String(port)).send(command: "T 1\n"))?.contains("RPRT 0") == true }) else {
                    throw PTTError(message: "自己開的 rigctld 沒有起來")
                }
                guard let dog = HamlibPTT.makeWatchdog(tcpPort: port, pid: sleeper.processIdentifier) else { throw PTTError(message: "看門的程序啟動不了") }
                Demo.spin(0.3)
                if query(port) != "1" || !sleeper.isRunning { problems.append("管線還在的時候看門的程序就動手了") }
                try? dog.pipe.close()
                if !Demo.wait(timeout: 6, until: { !sleeper.isRunning }) { problems.append("管線斷了之後看門的程序沒有結束指定的行程") }
                if query(port) != "0" { problems.append("管線斷了之後看門的程序沒有放開 PTT（查詢得到 \(query(port))）") }

                // 看門的程序（三）：使用者自己開著的 rigctld 那一種 PTT 也有它——按下之前啟動，成功放開之後收掉；
                // app 不在了由它放開 PTT，但 rigctld 是別人的，不可以結束
                let external = RigctldPTT(host: "127.0.0.1", port: String(port))
                try external.key(true)
                if !external.isGuarded || query(port) != "1" { problems.append("rigctld 模式按下之後：看門的程序\(external.isGuarded ? "在" : "不在")，查詢得到 \(query(port))") }
                try external.key(false)
                if external.isGuarded || query(port) != "0" { problems.append("rigctld 模式放開之後：看門的程序\(external.isGuarded ? "還在" : "收掉了")，查詢得到 \(query(port))") }
                try external.key(true)
                external.debugAbandon()
                if !Demo.wait(timeout: 6, until: { query(port) == "0" }) { problems.append("rigctld 模式：app 不在了之後，看門的程序沒有放開 PTT") }
                if !daemon.isRunning { problems.append("rigctld 模式：看門的程序把使用者的 rigctld 結束掉了") }
                // 看門的程序啟動不了：兩種用指令的 PTT 都不可以按
                PTTWatchdog.debugUnavailable = true
                let refused = (try? external.key(true)) == nil
                let refusedCAT = (try? HamlibPTT(model: 1, port: "", baud: 0).key(true)) == nil
                PTTWatchdog.debugUnavailable = false
                if !refused || !refusedCAT || query(port) != "0" {
                    problems.append("看門的程序啟動不了的時候：rigctld 模式\(refused ? "沒有按" : "按了")、CAT 模式\(refusedCAT ? "沒有按" : "按了")，查詢得到 \(query(port))")
                }
            } catch {
                problems.append("看門程序的測試沒有跑起來：\(error.localizedDescription)")
            }
        }
        report(name, problems.isEmpty, problems.isEmpty
               ? String(format: "Hamlib 有 %d 個型號、%d 個廠牌，設定裡的選單每個廠牌一個子選單；按下花了 %.2f 秒，查詢得到 1，放開之後 rigctld 結束；"
                            + "連續按下、放開 %d 次都成功（其中 %d 次第一個指令被剛啟動的 rigctld 掛斷、重試後成功）；序列埠不存在時回報「%@」；"
                            + "app 不在了，看門的程序會放開 PTT 並結束 rigctld；使用者自己開的 rigctld 那一種也有看門的程序（只放開，不結束它）；"
                            + "看門的程序啟動不了時不按 PTT", models.count, groups.count, startup, cycles, retried, failureText)
               : problems.joined(separator: "；"))
    }

    // MARK: 3. rigctld

    private static func testRigctld(_ address: String) {
        let parts = address.split(separator: ":").map(String.init)
        guard parts.count == 2 else {
            report("rigctld PTT", false, "位址格式是 主機:連接埠")
            return
        }
        let ptt = RigctldPTT(host: parts[0], port: parts[1])
        do {
            try ptt.key(true)
            let on = try ptt.send(command: "t\n").trimmingCharacters(in: .whitespacesAndNewlines)
            try ptt.key(false)
            let off = try ptt.send(command: "t\n").trimmingCharacters(in: .whitespacesAndNewlines)
            report("rigctld PTT", on == "1" && off == "0", "按下後查詢得到 \(on)，放開後得到 \(off)")
        } catch {
            report("rigctld PTT", false, error.localizedDescription)
        }
        // 連不上的位址要回報錯誤而不是卡住
        do {
            try RigctldPTT(host: "127.0.0.1", port: "1").key(true)
            report("rigctld 連線失敗的處理", false, "連不上卻沒有報錯")
        } catch {
            report("rigctld 連線失敗的處理", true, error.localizedDescription)
        }
    }

    // MARK: 4、5. 音訊裝置

    private static func testAudio(_ image: Data) {
        guard let device = AudioDevices.all().first(where: { $0.name.contains("BlackHole") && $0.inputChannels > 0 && $0.outputChannels > 0 }) else {
            report("音訊輸出", nil, "找不到 BlackHole 虛擬音效卡")
            report("BlackHole 自發自收", nil, "找不到 BlackHole 虛擬音效卡")
            return
        }
        guard let mode = Modes.find(12) else { return }
        let tx = CoreTransmitter()
        tx.setMode(mode.id)
        tx.setCallsign("N0CALL")
        guard let first = tx.encode(rgb: image), let second = tx.encode(rgb: image) else {
            report("音訊輸出", false, "編碼失敗")
            return
        }
        let tail = tx.finish()

        // 4. 只測輸出：排進去的取樣要在差不多一幀的時間內被裝置取完
        let output = AudioOutput()
        do {
            try output.start(deviceID: device.id)
            let begin = Date()
            output.enqueue(first.samples)
            let done = Demo.wait(timeout: mode.frameSeconds + 3) { output.playedSamples >= Int64(first.samples.count) }
            let elapsed = Date().timeIntervalSince(begin)
            output.stop()
            report("音訊輸出（\(device.name)）", done && abs(elapsed - mode.frameSeconds) < 0.5,
                   String(format: "%.2f 秒的訊號花了 %.2f 秒送完", mode.frameSeconds, elapsed))
        } catch {
            report("音訊輸出（\(device.name)）", false, error.localizedDescription)
            return
        }

        // 5. 自發自收：要有麥克風權限才能從輸入裝置收音
        var status = AVCaptureDevice.authorizationStatus(for: .audio)
        if status == .notDetermined {
            print("[selftest] 需要麥克風權限，等使用者回應（最多 20 秒）…")
            var answered = false
            AVCaptureDevice.requestAccess(for: .audio) { _ in answered = true }
            _ = Demo.wait(timeout: 20) { answered }
            status = AVCaptureDevice.authorizationStatus(for: .audio)
        }
        guard status == .authorized else {
            report("BlackHole 自發自收", nil, "沒有麥克風權限（狀態 \(status.rawValue)），無法從輸入裝置收音")
            return
        }
        let receiver = CoreReceiver()
        let queue = DispatchQueue(label: "nbtv.selftest.rx")
        var frames: [DecodedFrame] = []
        var peak: Float = 0
        var received = 0
        let input = AudioInput()
        input.onSamples = { samples in
            queue.async {
                receiver.push(samples)
                received += samples.count
                peak = max(peak, samples.map { abs($0) }.max() ?? 0)
                while let frame = receiver.pollFrame() { frames.append(frame) }
            }
        }
        do {
            try input.start(deviceID: device.id)
            try output.start(deviceID: device.id)
        } catch {
            report("BlackHole 自發自收", false, error.localizedDescription)
            return
        }
        output.enqueue(Demo.silence(seconds: 0.3))
        output.enqueue(first.samples)
        output.enqueue(second.samples)
        output.enqueue(tail + Demo.silence(seconds: 0.6))
        let got = Demo.wait(timeout: 2 * mode.frameSeconds + 5) { queue.sync { frames.count >= 2 } }
        output.stop()
        input.stop()
        let (decoded, level, count) = queue.sync { (frames, peak, received) }
        let good = decoded.filter { $0.decoded && $0.callsign == "N0CALL" && $0.modeID == mode.id }
        // 收到的畫面和發射端的預覽只差削波失真與音效卡的轉換
        let close = good.count == 2 && difference(good[0].rgb ?? Data(), first.preview) < 12 && difference(good[1].rgb ?? Data(), second.preview) < 12
        report("BlackHole 自發自收（\(mode.label)）", got && good.count == 2 && close,
               String(format: "收到 %d/2 張，收到 %.1f 秒的音訊，峰值 %.2f，輸出佇列中途空掉 %d 次", good.count,
                      Double(count) / Double(NBTV.sampleRate), level, max(0, output.underruns - 1)))
    }

    /// 驗證五項新功能：可自訂熱鍵、Spots 右鍵開 QRZ、鏡頭鎖定麥克風、CAT LSB 下方提醒、新舊模型過渡期（雙代收發＋一次性說明）。
    private static func testTransitionAndUXFeatures(_ coffee: Data) {
        // 1. 可自訂快捷鍵：預設值、序列化、合法性檢查與按鍵解析
        let def = KeyShortcut.defaultTransmit
        let rt = KeyShortcut.decode(def.encodedString)
        let f2 = KeyShortcut(keyCode: 120, modifiers: 0, keyLabel: "F2")
        let bareA = KeyShortcut(keyCode: 0, modifiers: 0, keyLabel: "A")
        let cmdQ = KeyShortcut(keyCode: 12, modifiers: NSEvent.ModifierFlags.command.rawValue, keyLabel: "Q")
        let optSpace = KeyShortcut(keyCode: 49, modifiers: NSEvent.ModifierFlags.option.rawValue, keyLabel: "Space")
        let hotkeyModel = AppModel(settings: AppSettings(store: nil), live: true, allowReporting: false)
        hotkeyModel.settings.callsign = ""
        let keyEvent = NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: [.command, .shift],
                                        timestamp: 0, windowNumber: 0, context: nil, characters: "T",
                                        charactersIgnoringModifiers: "t", isARepeat: false, keyCode: 17)
        let handled = keyEvent.map { hotkeyModel.handleHotkeyEvent($0) } ?? false
        let hotkeyOK = def.displayText == "⇧⌘T" && rt == def && f2.isAllowed && optSpace.isAllowed
            && !bareA.isAllowed && !cmdQ.isAllowed && handled && hotkeyModel.notice != nil
        report("可自訂快捷鍵（預設、驗證與觸發）", hotkeyOK,
               "預設=\(def.displayText)，F2=\(f2.isAllowed)，裸鍵攔截=\(!bareA.isAllowed)，系統鍵攔截=\(!cmdQ.isAllowed)")

        // 2. Spots 右鍵呼號開 QRZ.com：URL 格式化、安全字元過濾與呼叫外部開啟
        var opened: [URL] = []
        let prevOpen = SpotWindow.openExternalURL
        SpotWindow.openExternalURL = { opened.append($0) }
        defer { SpotWindow.openExternalURL = prevOpen }
        let ok1 = SpotWindow.openQRZ(for: " bx4acp ")
        let ok2 = SpotWindow.openQRZ(for: "W1AW/4")
        let bad1 = SpotWindow.openQRZ(for: "BX4ACP?evil=1")
        let bad2 = SpotWindow.openQRZ(for: "")
        let bad3 = SpotWindow.openQRZ(for: "BX4ACP#frag")
        let bad4 = SpotWindow.openQRZ(for: "/BX4ACP")
        let bad5 = SpotWindow.openQRZ(for: "W1AW//4")
        let qrzOK = ok1 && ok2 && !bad1 && !bad2 && !bad3 && !bad4 && !bad5
            && opened.map(\.absoluteString) == ["https://www.qrz.com/db/BX4ACP", "https://www.qrz.com/db/W1AW/4"]
        report("Spots 右鍵開 QRZ.com", qrzOK, opened.map(\.absoluteString).joined(separator: ", "))

        // 3. 鏡頭模式鎖定語音來源為麥克風
        let camSettings = AppSettings(store: nil)
        let camModel = AppModel(settings: camSettings, live: false, allowReporting: false)
        camModel.setSourceKind(.video)
        camModel.setVoiceSource(.video)
        let videoAllowsTrack = !camModel.voiceSourceLockedToMicrophone && camSettings.voiceSource == .video
        camModel.setSourceKind(.camera)
        let lockedAfterSwitch = camModel.voiceSourceLockedToMicrophone && camSettings.voiceSource == .microphone
        camModel.setVoiceSource(.video)
        let staysMicInCamera = camSettings.voiceSource == .microphone
        report("鏡頭模式鎖定麥克風", videoAllowsTrack && lockedAfterSwitch && staysMicInCamera)

        // 4. CAT 偵測到 LSB／LSB-D 時主畫面下方提醒（含實連假 rigctld 輪詢）
        let lsbSettings = AppSettings(store: nil)
        lsbSettings.pttMode = .rigctld
        let lsbModel = AppModel(settings: lsbSettings, live: false, allowReporting: false)
        lsbModel.catRigMode = Int(NBTV_CAT_USB)
        let noWarnUSB = lsbModel.lsbWarningText == nil
        lsbModel.catRigMode = Int(NBTV_CAT_LSB)
        let warnLSB = lsbModel.lsbWarningText?.contains("LSB") == true
        lsbModel.catRigMode = Int(NBTV_CAT_PKTLSB)
        let warnPKTLSB = lsbModel.lsbWarningText?.contains("LSB-D") == true
        lsbSettings.pttMode = .none
        let noWarnWithoutCAT = lsbModel.lsbWarningText == nil
        var liveLSBOK = false
        var rigMode = "LSB"
        if let rig = FakeRigctld(dropFirst: 0, reply: nil, respond: { cmd in
            if cmd == "+f" { return "get_freq:\nFrequency: 7074000\nRPRT 0\n" }
            if cmd == "+m" { return "get_mode:\nMode: \(rigMode)\nPassband: 2400\nRPRT 0\n" }
            return "RPRT -4\n"
        }) {
            defer { rig.stop() }
            let liveSettings = AppSettings(store: nil)
            liveSettings.pttMode = .rigctld
            liveSettings.rigHost = "127.0.0.1"
            liveSettings.rigPort = String(rig.port)
            let liveModel = AppModel(settings: liveSettings, live: true, allowReporting: false)
            defer { liveModel.shutdown() }
            let t0 = ProcessInfo.processInfo.systemUptime
            liveModel.pollCATModeMonitor(now: t0, forceInTests: true)
            liveModel.pollCATModeMonitor(now: t0 + 1, forceInTests: true)
            let gotLSB = Demo.wait(timeout: 3) { liveModel.lsbWarningText?.contains("LSB") == true }
            rigMode = "USB"
            liveModel.pollCATModeMonitor(now: t0 + 5, forceInTests: true)
            let clearedUSB = Demo.wait(timeout: 3) { liveModel.lsbWarningText == nil }
            liveLSBOK = gotLSB && clearedUSB
        }
        report("CAT LSB 偵測下方提醒", noWarnUSB && warnLSB && warnPKTLSB && noWarnWithoutCAT && liveLSBOK)

        // 5. 新舊模型過渡期：19 份新版權重全載入、單接收機同時解新舊兩代、舊版一次性取代說明
        let cleanCountOK = LearnedModel.cleanLoaded.count == LearnedModel.cleanResourceNames.count
            && MergeWeights.cleanLoaded.count == MergeWeights.cleanResourceNames.count
            && MergeWeights.allModelIDs.allSatisfy { LearnedModel.allIDs.contains($0) }
        // 單一 CoreReceiver 連續接收舊版 (261123-4) 與新版 (261226-25) 的模式 14
        let rx = CoreReceiver()
        rx.searchAllFamilies()
        rx.setMerging(true)
        func loopbackGen(_ gen: ModelGeneration, modeID: Int) -> UInt32 {
            let tx = CoreTransmitter(generation: gen)
            guard tx.setMode(modeID), let mode = Modes.find(modeID),
                  let pic = Demo.enlarge(coffee, to: mode.pictureSize) else { return 0 }
            tx.setCallsign("BX4ACP")
            guard let f = tx.encode(rgb: pic) else { return 0 }
            let audio = Demo.silence(seconds: 0.25) + f.samples + tx.finish() + Demo.silence(seconds: 0.5)
            rx.reset()
            var gotID: UInt32 = 0
            for i in stride(from: 0, to: audio.count, by: 1920) {
                rx.push(Array(audio[i..<min(i + 1920, audio.count)]))
                while let frame = rx.pollFrame() {
                    if frame.decoded { gotID = frame.decodedModelID }
                }
            }
            rx.finish()
            while let frame = rx.pollFrame() {
                if frame.decoded { gotID = frame.decodedModelID }
            }
            return gotID
        }
        let rx14Old = loopbackGen(.legacy, modeID: 14)
        let rx14New = loopbackGen(.cleanRoom, modeID: 14)
        let rx8Old = loopbackGen(.legacy, modeID: 8)
        let rx8New = loopbackGen(.cleanRoom, modeID: 8)
        // 低訊雜比（-4.0 dB，標頭失敗時）仍能透過咬尾迴旋碼最大概似正確辨識新版模式 14（261226-25）
        let rx14NewWeakOK: Bool = {
            let tx = CoreTransmitter(generation: .cleanRoom)
            guard tx.setMode(14), let mode = Modes.find(14),
                  let pic = Demo.enlarge(coffee, to: mode.pictureSize) else { return false }
            tx.setCallsign("BX4ACP")
            var signal: [Float] = []
            for _ in 0..<5 {
                guard let f = tx.encode(rgb: pic) else { return false }
                signal += f.samples
            }
            signal += tx.finish()
            let power = signal.reduce(0.0) { $0 + Double($1) * Double($1) } / Double(max(1, signal.count))
            let sigma = sqrt(power / pow(10.0, -4.0 / 10.0) * (Double(NBTV.sampleRate) / 2.0) / 3000.0)
            var audio = Demo.silence(seconds: 0.25) + signal + Demo.silence(seconds: 0.5)
            var rng: UInt64 = 0x2468ACE013579BDF
            func nextUniform() -> Double {
                rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17
                return (Double(rng >> 11) + 0.5) / 9007199254740992.0
            }
            for i in audio.indices {
                let u1 = nextUniform(), u2 = nextUniform()
                audio[i] += Float(sigma * sqrt(-2.0 * log(u1)) * cos(2.0 * .pi * u2))
            }
            rx.reset()
            var decoded = 0, matched = 0, noHeader = 0
            let expected = LearnedModel.id(modeID: 14, generation: .cleanRoom) ?? 0
            for i in stride(from: 0, to: audio.count, by: 960) {
                rx.push(Array(audio[i..<min(i + 960, audio.count)]))
                while let frame = rx.pollFrame() {
                    if frame.decoded {
                        decoded += 1
                        if !frame.headerOK { noHeader += 1 }
                        if frame.decodedModelID == expected { matched += 1 }
                    }
                }
            }
            rx.finish()
            while let frame = rx.pollFrame() {
                if frame.decoded {
                    decoded += 1
                    if !frame.headerOK { noHeader += 1 }
                    if frame.decodedModelID == expected { matched += 1 }
                }
            }
            return decoded >= 3 && noHeader >= 1 && matched == decoded
        }()
        let dualRxOK = rx14Old == LearnedModel.id(modeID: 14, generation: .legacy)
            && rx14New == LearnedModel.id(modeID: 14, generation: .cleanRoom)
            && rx8Old == LearnedModel.id(modeID: 8, generation: .legacy)
            && rx8New == LearnedModel.id(modeID: 8, generation: .cleanRoom)
            && rx14NewWeakOK

        let trSettings = AppSettings(store: nil)
        let trModel = AppModel(settings: trSettings, live: true, allowReporting: false)
        let defaultLegacy = trSettings.modelGeneration == .legacy && !trSettings.legacyModelNoticeSeen
        trModel.checkLegacyModelNotice()
        let poppedOnce = trModel.showLegacyModelNotice
        trModel.dismissLegacyModelNotice()
        let dismissed = !trModel.showLegacyModelNotice && trSettings.legacyModelNoticeSeen
        trModel.setModelGeneration(.cleanRoom)
        trModel.setModelGeneration(.legacy)
        let staysDismissed = !trModel.showLegacyModelNotice
        // 驗證「改用新版模型」按鈕也會同時標記已看過並切換世代
        let trSettings2 = AppSettings(store: nil)
        let trModel2 = AppModel(settings: trSettings2, live: true, allowReporting: false)
        trModel2.checkLegacyModelNotice()
        trModel2.switchToCleanRoomModels()
        let switchedClean = trSettings2.modelGeneration == .cleanRoom && trSettings2.legacyModelNoticeSeen && !trModel2.showLegacyModelNotice

        report("新舊模型過渡期（雙代載入、雙代自動接收、一次性說明）",
               cleanCountOK && dualRxOK && defaultLegacy && poppedOnce && dismissed && staysDismissed && switchedClean,
               String(format: "新版載入 %d+%d，M14 %08X/%08X，M8 %08X/%08X",
                      LearnedModel.cleanLoaded.count, MergeWeights.cleanLoaded.count,
                      rx14Old, rx14New, rx8Old, rx8New))
    }
}
