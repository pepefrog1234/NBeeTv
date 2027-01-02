// 主視窗：頂列、左側主區（畫面、訊號、最近收到、頻譜）、右側欄、底列。
import CNBTV
import SwiftUI
import UniformTypeIdentifiers

struct MainWindowView: View {
    @EnvironmentObject var model: AppModel
    /// 算示範圖時沒有真的視窗控制鈕，照版面稿畫三個灰點
    var placeholderControls = false
    /// 有檔案正拖在視窗上
    @State private var dropTargeted = false

    var body: some View {
        VStack(spacing: 0) {
            HeaderBar(placeholderControls: placeholderControls)
            Rectangle().fill(Theme.barBorder).frame(height: 1)
            HStack(spacing: 0) {
                MainColumn()
                    .overlay(alignment: .bottom) {
                        // 解錄音檔的進度與結果：疊在頻譜那一塊上，不擋住正在進來的畫面，也不擋住右側欄
                        if let decode = model.recordingDecode {
                            RecordingBanner(decode: decode)
                                .padding(.horizontal, 20)
                                .padding(.bottom, 44)
                        }
                    }
                Rectangle().fill(Theme.barBorder).frame(width: 1)
                SidePanel().frame(width: 319)
            }
            .overlay(alignment: .top) {
                VStack(spacing: 10) {
                    // PTT 的指令沒有成功、電台可能還在發射：疊在最上面講，要使用者自己按掉（底列的一行字太容易沒看到）
                    if let warning = model.pttWarning {
                        PTTWarningBanner(text: warning) { model.pttWarning = nil }
                    }
                    // 新舊模型過渡期：首次使用舊版模型時顯示的一次性取代預告（非阻塞，不擋停止發射）
                    if model.showLegacyModelNotice {
                        LegacyModelTransitionBanner(
                            canSwitchNow: model.txPhase == .idle && LearnedModel.hasCleanRoomModels,
                            switchToNew: { model.switchToCleanRoomModels() },
                            dismiss: { model.dismissLegacyModelNotice() }
                        )
                    }
                }
                .padding(.top, 14)
                .padding(.horizontal, 24)
            }
            if let lsbWarning = model.lsbWarningText {
                Rectangle().fill(Theme.barBorder).frame(height: 1)
                LSBWarningBar(text: lsbWarning)
            }
            Rectangle().fill(Theme.barBorder).frame(height: 1)
            FooterBar()
        }
        .font(Theme.ui(13))
        .foregroundColor(Theme.text)
        .background(Theme.background)
        .environment(\.colorScheme, .dark)
        // 錄音檔（或放著錄音檔的資料夾）拖進視窗：解碼（見 AppModel.decodeRecordings）
        .onDrop(of: [.fileURL], isTargeted: $dropTargeted) { providers in
            MainWindowView.loadURLs(providers) { model.decodeRecordings($0) }
            return true
        }
        .overlay {
            if dropTargeted {
                RoundedRectangle(cornerRadius: 14)
                    .strokeBorder(Theme.rx, style: StrokeStyle(lineWidth: 3, dash: [10, 6]))
                    .background(RoundedRectangle(cornerRadius: 14).fill(Theme.background.opacity(0.72)))
                    .overlay(Text(L("放開就開始解碼錄音檔")).font(Theme.ui(18, .semibold)).foregroundColor(Theme.rx))
                    .padding(10)
                    .allowsHitTesting(false)
            }
        }
    }

    /// 拖進來的項目 → 檔案的 URL（全部取到之後在主執行緒上交給 done）。
    static func loadURLs(_ providers: [NSItemProvider], done: @escaping ([URL]) -> Void) {
        let group = DispatchGroup()
        let lock = NSLock()
        var urls: [URL] = []
        for provider in providers where provider.hasItemConformingToTypeIdentifier(UTType.fileURL.identifier) {
            group.enter()
            _ = provider.loadObject(ofClass: URL.self) { url, _ in
                if let url {
                    lock.lock()
                    urls.append(url)
                    lock.unlock()
                }
                group.leave()
            }
        }
        group.notify(queue: .main) { done(urls) }
    }
}

/// 解錄音檔的進度與結果：疊在主畫面上方的一條。解的時候可以停止；解完說明解出了什麼，可以存語音、關掉這一條。
struct RecordingBanner: View {
    @EnvironmentObject var model: AppModel
    let decode: RecordingDecode

    var body: some View {
        HStack(alignment: .center, spacing: 14) {
            Image(systemName: decode.running ? "waveform" : (decode.pictures > 0 || decode.voiceSeconds > 0 ? "checkmark.circle.fill" : "exclamationmark.circle"))
                .font(.system(size: 20, weight: .semibold))
                .foregroundColor(Theme.rx)
                .frame(width: 24)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 5) {
                Text(title).font(Theme.ui(14, .bold)).foregroundColor(Theme.text)
                ForEach(Array(details.enumerated()), id: \.offset) { _, line in
                    Text(line).font(Theme.ui(12.5)).foregroundColor(Theme.secondary).fixedSize(horizontal: false, vertical: true)
                }
                if decode.running {
                    LevelBar(fraction: decode.progress, color: Theme.rx).frame(maxWidth: 360)
                }
            }
            Spacer(minLength: 8)
            if decode.running {
                bannerButton(L("停止")) { model.stopRecordingDecode() }
            } else {
                if !decode.voices.isEmpty { bannerButton(L("儲存語音…"), filled: true) { model.saveRecordingVoice() } }
                bannerButton(L("關閉")) { model.dismissRecordingDecode() }
            }
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 12)
        .frame(maxWidth: 760)
        .background(RoundedRectangle(cornerRadius: 10).fill(Theme.panel))
        .overlay(RoundedRectangle(cornerRadius: 10).strokeBorder(Theme.rxPillRing, lineWidth: 1))
        .shadow(color: .black.opacity(0.5), radius: 12, y: 4)
    }

    private var title: String {
        if decode.running {
            return decode.total > 1 ? L("正在解碼錄音檔（第 %d 個，共 %d 個）", decode.number, decode.total) : L("正在解碼錄音檔")
        }
        return decode.stopped != nil ? L("錄音檔沒有解完") : L("錄音檔解完了")
    }

    private var details: [String] {
        if decode.running {
            var line = L("「%@」%d%%", decode.current ?? "", Int((decode.progress * 100).rounded(.down)))
            let pictures = model.recordingPictures
            if pictures > 0 { line += " · " + L("已解出 %d 張畫面", pictures) }
            return [line]
        }
        var lines: [String] = []
        let decoded = decode.results.filter { $0.error == nil }
        var summary = decode.results.count == 1 ? L("「%@」：%d 張畫面", decode.results[0].name, decode.pictures)
                                                : L("%d 個錄音檔：%d 張畫面", decode.results.count, decode.pictures)
        if decode.voiceSeconds > 0 { summary += L("，語音 %@", AppModel.clock(decode.voiceSeconds)) }
        if !decoded.isEmpty || decode.results.count > 1 { lines.append(summary) }
        if let reason = decode.stopped { lines.append(L("停下來的原因：%@；已經解出來的留著", reason)) }
        for failed in decode.results where failed.error != nil {
            lines.append(L("「%@」讀不了：%@", failed.name, failed.error ?? ""))
        }
        if !decoded.isEmpty, decode.pictures == 0, decode.voiceSeconds == 0 {
            lines.append(L("沒有解出畫面：錄音裡可能沒有這個 app 的訊號，或訊號太弱。"))
        }
        if !decode.voices.isEmpty { lines.append(L("語音存成 WAV 時，時間和錄音檔對得上。")) }
        return lines
    }

    private func bannerButton(_ title: String, filled: Bool = false, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title)
                .font(Theme.ui(13, .semibold))
                .foregroundColor(filled ? Theme.background : Theme.text)
                .padding(.horizontal, 14)
                .frame(height: 28)
                .background(RoundedRectangle(cornerRadius: 6).fill(filled ? Theme.rx : Theme.button))
                .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
    }
}

/// PTT 的指令沒有成功、電台可能還在發射時的警告：疊在主畫面上方的一條，按了「知道了」才消失。
/// 不用系統的對話框：對話框開著的時候主視窗的按鈕（包括停止發射）都按不了，app 也結束不了
/// （連 `kill` 送來的結束要求都被擋住），對一個可能正在發射的 app 來說太危險。
struct PTTWarningBanner: View {
    let text: String
    let dismiss: () -> Void

    var body: some View {
        HStack(alignment: .top, spacing: 12) {
            Image(systemName: "exclamationmark.triangle.fill")
                .font(.system(size: 20, weight: .bold))
                .padding(.top, 1)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 4) {
                Text(L("PTT 可能還按著")).font(Theme.ui(15, .bold))
                Text(text).font(Theme.ui(13)).fixedSize(horizontal: false, vertical: true)
            }
            Spacer(minLength: 8)
            Button(action: dismiss) {
                Text(L("知道了"))
                    .font(Theme.ui(13, .semibold))
                    .foregroundColor(Theme.tx)
                    .padding(.horizontal, 14)
                    .frame(height: 28)
                    .background(RoundedRectangle(cornerRadius: 6).fill(Theme.txInk))
                    .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
        }
        .foregroundColor(Theme.txInk)
        .padding(.horizontal, 16)
        .padding(.vertical, 12)
        .frame(maxWidth: 760)
        .background(RoundedRectangle(cornerRadius: 10).fill(Theme.tx))
        .shadow(color: .black.opacity(0.5), radius: 12, y: 4)
    }
}

/// 新舊模型過渡期一次性說明橫幅：告知使用者目前使用的是舊版模型，未來會由新版無版權模型取代。
struct LegacyModelTransitionBanner: View {
    let canSwitchNow: Bool
    let switchToNew: () -> Void
    let dismiss: () -> Void

    var body: some View {
        HStack(alignment: .top, spacing: 12) {
            Image(systemName: "info.circle.fill")
                .font(.system(size: 20, weight: .semibold))
                .foregroundColor(Theme.rx)
                .padding(.top, 1)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 4) {
                Text(L("目前正處於新舊模型過渡期")).font(Theme.ui(14, .bold)).foregroundColor(Theme.text)
                Text(L("你目前發射使用的是舊版影像模型，未來將會被新版模型取代並移除。接收端已同時支援新舊兩版模型，隨時可在「設定」中切換為新版模型。"))
                    .font(Theme.ui(12.5))
                    .foregroundColor(Theme.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
            Spacer(minLength: 8)
            HStack(spacing: 8) {
                if canSwitchNow {
                    Button(action: switchToNew) {
                        Text(L("改用新版模型"))
                            .font(Theme.ui(13, .semibold))
                            .foregroundColor(Theme.background)
                            .padding(.horizontal, 12)
                            .frame(height: 28)
                            .background(RoundedRectangle(cornerRadius: 6).fill(Theme.rx))
                            .contentShape(Rectangle())
                    }
                    .buttonStyle(.plain)
                }
                Button(action: dismiss) {
                    Text(L("知道了"))
                        .font(Theme.ui(13, .semibold))
                        .foregroundColor(Theme.text)
                        .padding(.horizontal, 12)
                        .frame(height: 28)
                        .background(RoundedRectangle(cornerRadius: 6).fill(Theme.button))
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
            }
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 12)
        .frame(maxWidth: 780)
        .background(RoundedRectangle(cornerRadius: 10).fill(Theme.panel))
        .overlay(RoundedRectangle(cornerRadius: 10).strokeBorder(Theme.rxPillRing, lineWidth: 1))
        .shadow(color: .black.opacity(0.5), radius: 12, y: 4)
    }
}

/// 偵測到電台使用 LSB／LSB-D 模式時，顯示於主視窗下方的提醒列。
struct LSBWarningBar: View {
    let text: String

    var body: some View {
        HStack(spacing: 8) {
            Image(systemName: "exclamationmark.triangle.fill")
                .font(.system(size: 13, weight: .bold))
                .accessibilityHidden(true)
            Text(text)
                .font(Theme.ui(12.5, .semibold))
                .lineLimit(2)
                .fixedSize(horizontal: false, vertical: true)
            Spacer(minLength: 0)
        }
        .foregroundColor(Theme.txInk)
        .padding(.horizontal, 16)
        .padding(.vertical, 7)
        .background(Theme.tx)
    }
}

struct HeaderBar: View {
    @EnvironmentObject var model: AppModel
    @Environment(\.openWindow) private var openWindow
    let placeholderControls: Bool
    /// 頂列的高度：上下各 10 的留白加上 32 的內容
    static let height: CGFloat = 52

    var body: some View {
        HStack(spacing: 16) {
            HStack(spacing: 14) {
                // 真的視窗在這個位置是紅黃綠三個控制鈕（TitlebarButtonLayout 把它們排到這裡），留出它們的寬度；
                // 算示範圖時照版面稿畫三個灰點
                if placeholderControls {
                    HStack(spacing: 8) {
                        ForEach(0..<3, id: \.self) { _ in Circle().fill(Theme.trafficLight).frame(width: 12, height: 12) }
                    }
                    .accessibilityHidden(true)
                } else {
                    Color.clear.frame(width: TitlebarMetrics.buttonsWidth, height: 12).accessibilityHidden(true)
                }
                Text(AppIdentity.windowTitle).font(Theme.ui(13, .semibold))
                if Voice.available {
                    ViewThatFits(in: .horizontal) {
                        spotButtons.labelStyle(.titleAndIcon)
                        spotButtons.labelStyle(.titleOnly)
                    }
                }
            }
            .frame(maxWidth: .infinity, alignment: .leading)

            StatusPill()

            HStack(spacing: 10) {
                Text(L("我的呼號")).font(Theme.ui(12)).foregroundColor(Theme.secondary)
                Text(model.settings.callsign.isEmpty ? L("未設定") : model.settings.callsign)
                    .font(Theme.mono(13, .semibold))
                    .foregroundColor(model.settings.callsign.isEmpty ? Theme.tertiary : Theme.text)
                    .padding(.trailing, 6)
                if model.settings.pttMode.usesCAT {
                    CATButton()
                }
                ScheduleButton()
                Button {
                    openWindow(id: "settings")
                } label: {
                    Icon(kind: .settings)
                        .frame(width: 32, height: 32)
                        .background(RoundedRectangle(cornerRadius: 6).fill(Theme.button))
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .accessibilityLabel(L("設定"))
            }
            .frame(maxWidth: .infinity, alignment: .trailing)
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 10)
        .background(Theme.bar)
    }

    private var spotButtons: some View {
        HStack(spacing: 6) {
            ForEach(SpotSource.allCases, id: \.self) { source in
                Button { openWindow(id: source.rawValue) } label: {
                    Label(source.buttonTitle, systemImage: source == .hamDV ? "globe" : "antenna.radiowaves.left.and.right")
                        .font(Theme.ui(12, .semibold))
                        .foregroundColor(Theme.secondary)
                        .padding(.horizontal, 10)
                        .frame(height: 32)
                        .background(RoundedRectangle(cornerRadius: 6).fill(Theme.button))
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .help(source.title + " · " + source.domain)
            }
        }
    }
}

/// 頂列中間的狀態膠囊：接收中（青）或發射中（橘）。
struct StatusPill: View {
    @EnvironmentObject var model: AppModel

    var body: some View {
        if model.txPhase != .idle {
            HStack(spacing: 8) {
                Circle().fill(Theme.txInk).frame(width: 8, height: 8)
                Text(model.txPhase == .starting ? L("準備發射") : L("發射中")).font(Theme.ui(13, .bold))
                if model.isOnAir {
                    Text(txModeLabel).font(Theme.ui(13, .medium))
                    Text(AppModel.clock(model.txElapsed)).font(Theme.mono(13, .semibold))
                }
            }
            .foregroundColor(Theme.txInk)
            .padding(.horizontal, 14)
            .frame(height: 32)
            .background(RoundedRectangle(cornerRadius: 16).fill(Theme.tx))
        } else {
            HStack(spacing: 8) {
                Circle().fill(Theme.rx).frame(width: 8, height: 8)
                Text(model.decodingRecording ? L("解碼錄音檔") : L("接收中")).font(Theme.ui(13, .semibold)).foregroundColor(Theme.rx)
                Text(detail).foregroundColor(Theme.secondary)
            }
            .padding(.horizontal, 14)
            .frame(height: 32)
            // 外框用兩層實心的圓角矩形疊出來（半圓的兩端用描邊畫會多出一小段直線）
            .background(RoundedRectangle(cornerRadius: 15).fill(Theme.rxPill).padding(1))
            .background(RoundedRectangle(cornerRadius: 16).fill(Theme.rxPillRing))
        }
    }

    private var txModeLabel: String {
        switch model.activeTransmitMode {
        case .picture: return L("影像")
        case .voice(let layout): return (model.txVoiceLayout ?? layout).title
        }
    }

    private var detail: String {
        if model.decodingRecording, let decode = model.recordingDecode { return "\(Int((decode.progress * 100).rounded(.down)))%" }
        if let layout = model.receivedPureVoice?.title {
            return model.voiceRxSynced ? "\(layout) · \(L("收到語音"))" : layout
        }
        if model.voiceRxSynced {
            return model.syncCallsign.isEmpty ? L("影像＋語音") : "\(L("影像＋語音")) · \(model.syncCallsign)"
        }
        guard model.synced else { return L("等待訊號") }
        return model.syncCallsign.isEmpty ? L("已同步") : L("已同步 %@", model.syncCallsign)
    }
}

struct FooterBar: View {
    @EnvironmentObject var model: AppModel

    var body: some View {
        HStack(spacing: 24) {
            item(L("音訊輸入"), model.inputDeviceName)
            item(L("音訊輸出"), model.outputDeviceName)
            item("PTT", model.settings.pttSummary)
            Spacer(minLength: 12)
            if let notice = model.notice {
                Button {
                    model.notice = nil
                } label: {
                    Text(notice).foregroundColor(Theme.tx).lineLimit(1).truncationMode(.tail)
                }
                .buttonStyle(.plain)
                .help(L("按一下關閉這則訊息"))
            }
        }
        .font(Theme.ui(12))
        .foregroundColor(Theme.secondary)
        .padding(.horizontal, 16)
        .frame(height: 28)
        .background(Theme.bar)
    }

    private func item(_ label: String, _ value: String) -> some View {
        HStack(spacing: 12) {
            Text(label)
            Text(value).foregroundColor(Theme.text).lineLimit(1)
        }
    }
}

/// 左側主區。畫面最寬 576 pt（96×72 的六倍）；視窗變大時多出來的寬度給右邊的面板、高度給頻譜。
/// 版面稿是用 CSS 的彈性盒排的，這裡照同樣的規則把各塊的大小算出來：
///   * 右邊一欄至少 280 pt 寬，縮圖三張一列、隨欄寬放大（最多 128 pt 寬）；最近收到最多佔兩列的高度，更多張在裡面捲動
///   * 上半部的高度取「畫面加資訊列」與「訊號面板加最近收到」兩者較高的，但要留至少 192 pt 給頻譜
struct MainColumn: View {
    @EnvironmentObject var model: AppModel

    var body: some View {
        GeometryReader { geo in
            // 最近收到一次看得到兩列（六張），更早的在那一塊裡面捲動，所以版面只看前六張
            let showMessage = Voice.available && model.settings.reporterEnabled
            let messageHeight = showMessage ? ReporterMessageBar.height + 8 : 0
            let metrics = Metrics(width: geo.size.width - 40, height: geo.size.height - 36 - messageHeight,
                                  frames: min(model.history.count, RecentPanel.visibleCount))
            VStack(spacing: 16) {
                HStack(alignment: .top, spacing: 16) {
                    PictureSection(pictureHeight: metrics.pictureHeight)
                        .frame(width: metrics.pictureWidth, height: metrics.topHeight)
                    VStack(spacing: 12) {
                        StatusPanel().frame(maxHeight: .infinity)
                        RecentPanel(thumbnailWidth: metrics.thumbnailWidth)
                    }
                    .frame(maxWidth: .infinity)
                    .frame(height: metrics.topHeight)
                }
                VStack(spacing: 8) {
                    if showMessage { ReporterMessageBar() }
                    SpectrumSection().frame(maxHeight: .infinity)
                }
            }
            .padding(.top, 20)
            .padding(.horizontal, 20)
            .padding(.bottom, 16)
        }
    }

    struct Metrics {
        let pictureWidth: CGFloat
        let pictureHeight: CGFloat
        let topHeight: CGFloat
        let thumbnailWidth: CGFloat

        init(width: CGFloat, height: CGFloat, frames: Int) {
            let infoBar = PictureSection.infoBarHeight
            let statusMinimum = StatusPanel.minimumHeight   // 訊號面板放得下所有列的最小高度
            let spectrumMinimum: CGFloat = 192
            let tallest = max(300, height - 16 - spectrumMinimum)

            var picture = min(576, max(288, width - 16 - 280))
            let column = width - picture - 16
            let rows: CGFloat = frames == 0 ? 0 : (frames > 3 ? 2 : 1)
            var thumbnail = min(128, max(40, (column - 24 - 16) / 3))
            // 最近收到的高度：留白與標題 52，加上每一列縮圖（4:3）與下面 18 的說明；沒有畫面時是固定的提示框
            func recentHeight(_ thumbnail: CGFloat) -> CGFloat {
                rows == 0 ? 242 : 52 + rows * (thumbnail * 0.75 + 18) + (rows - 1) * 10
            }
            var top = max(picture * 0.75 + infoBar, statusMinimum + 12 + recentHeight(thumbnail))
            if top > tallest {
                // 視窗不夠高：先縮縮圖，再不夠就縮畫面
                top = tallest
                if rows > 0 {
                    let available = top - statusMinimum - 12
                    thumbnail = min(thumbnail, max(40, ((available - 52 - (rows - 1) * 10) / rows - 18) * 4 / 3))
                }
                picture = min(picture, (top - infoBar) * 4 / 3)
            }
            pictureWidth = picture
            pictureHeight = picture * 0.75
            topHeight = top
            thumbnailWidth = thumbnail
        }
    }
}

/// qso.freedv.org 的 Message 欄。編輯時不改動設定頁的連線狀態，也不逐字送出草稿。
private struct ReporterMessageBar: View {
    static let height: CGFloat = 28
    @EnvironmentObject private var model: AppModel
    @State private var draft = ""
    @FocusState private var editing: Bool

    var body: some View {
        let text = draft.trimmingCharacters(in: .whitespaces)
        let valid = AppModel.validReporterMessage(text)
        let canUpdate = valid && text != model.reporterPublicMessage
        let canClear = !draft.isEmpty || !model.reporterPublicMessage.isEmpty
        let label = L("FreeDV 公開訊息")
        let hint = valid ? L("按 Enter 更新公開訊息，離線時會在下次連線後送出。") : L("請輸入單行訊息，最多 80 個字。")
        HStack(spacing: 8) {
            HStack(spacing: 6) {
                Circle().fill(model.reporterOnline ? Theme.rx : Theme.tertiary).frame(width: 7, height: 7)
                Text(label).font(Theme.ui(13, .semibold)).foregroundColor(Theme.secondary)
            }
            .fixedSize()
            .help(model.reporterMessage)
            TextField("", text: $draft, prompt: Text("qso.freedv.org"))
                .textFieldStyle(.plain)
                .focused($editing)
                .onSubmit { apply(draft) }
                .onExitCommand { draft = model.reporterPublicMessage; editing = false }
                .accessibilityLabel(label)
                .accessibilityHint(hint)
                .padding(.horizontal, 10)
                .frame(maxWidth: .infinity)
                .frame(height: Self.height)
                .background(RoundedRectangle(cornerRadius: 6).fill(Theme.well))
                .overlay(RoundedRectangle(cornerRadius: 6)
                    .strokeBorder(!valid ? Theme.tx : editing ? Theme.rx : Theme.buttonRing, lineWidth: 1))
                .help(hint)
            Text("\(text.unicodeScalars.count)/\(NBTV_REPORTER_MESSAGE_MAX)")
                .font(Theme.mono(11)).foregroundColor(valid ? Theme.tertiary : Theme.tx)
                .fixedSize().help(hint)
            Button(L("更新")) { apply(draft) }
                .buttonStyle(SmallButtonStyle(enabled: canUpdate)).disabled(!canUpdate).help(hint)
            Button(L("清除")) { apply("") }
                .buttonStyle(SmallButtonStyle(enabled: canClear)).disabled(!canClear)
        }
        .frame(height: Self.height)
        .onAppear { draft = model.reporterPublicMessage }
    }

    private func apply(_ message: String) {
        guard model.applyReporterMessage(message) else { return }
        draft = model.reporterPublicMessage
        editing = false
    }
}
