// 主區的四塊：收到的畫面、訊號（或發射）面板、最近收到、音訊頻譜。
import SwiftUI

/// 96×72（或 192×144）的畫面放大顯示，用最近鄰，不要糊掉。
/// 直接用 CoreGraphics 畫：SwiftUI 的 Image 在離屏算圖時不保證照 interpolation(.none) 做。
struct PixelImage: View {
    let image: CGImage

    var body: some View {
        Canvas(opaque: true, rendersAsynchronously: false) { context, size in
            context.withCGContext { cg in
                cg.setFillColor(CGColor(red: 0, green: 0, blue: 0, alpha: 1))
                cg.fill(CGRect(origin: .zero, size: size))
                cg.interpolationQuality = .none
                // Canvas 的座標原點在左上，CGImage 要上下翻過來畫
                cg.translateBy(x: 0, y: size.height)
                cg.scaleBy(x: 1, y: -1)
                cg.draw(image, in: CGRect(origin: .zero, size: size))
            }
        }
    }
}

/// 疊在收到的畫面左上角的訊雜比：那一張收到當下接收機量到的值。設定裡的「在收到的畫面上標示訊雜比」打開才顯示。
struct SNRBadge: View {
    let frame: AppModel.ReceivedFrame
    var compact = false

    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            if compact {
                Text(AppModel.snrText(frame.snrDb))
                if !frame.modelName.isEmpty { Text(frame.modelName) }
            } else {
                Text(frame.snrStamp)
            }
        }
            .font(Theme.mono(compact ? 10 : 13, .semibold))
            .foregroundColor(.white)
            .lineLimit(1)
            .fixedSize()
            .padding(.horizontal, compact ? 3 : 6)
            .padding(.vertical, compact ? 1 : 3)
            .background(RoundedRectangle(cornerRadius: compact ? 2 : 4).fill(Color.black.opacity(0.62)))
            .padding(compact ? 2 : 8)
            .accessibilityLabel(L("訊雜比 %@", AppModel.snrText(frame.snrDb)) + (frame.modelName.isEmpty ? "" : " · " + frame.modelName))
    }
}

struct PictureSection: View {
    @EnvironmentObject var model: AppModel
    /// 畫面（4:3）的高度；剩下的高度都給下方的資訊列
    let pictureHeight: CGFloat
    /// 畫面下方資訊列的最小高度：上下各 9 的留白加上 28 的內容
    static let infoBarHeight: CGFloat = 46

    var body: some View {
        let onAir = model.txPhase != .idle
        VStack(spacing: 0) {
            picture.frame(maxWidth: .infinity).frame(height: pictureHeight)
            infoBar.frame(maxWidth: .infinity, maxHeight: .infinity).background(Theme.panel)
        }
        .background(Theme.well)
        .clipShape(RoundedRectangle(cornerRadius: 8))
        .outerRing(onAir ? Theme.tx : Theme.separator, width: onAir ? 2 : 1, radius: 8)
    }

    @ViewBuilder private var picture: some View {
        if model.txPhase != .idle {
            if model.switchingPauseVoice {
                TxWaveformView(bins: model.txWaveform, title: L("切換語音中…"),
                               detail: model.txPhase == .stopping ? L("語音收尾中") : "",
                               levelDb: model.voiceTxLevelDb, active: false)
            } else if model.picturePaused {
                let detail = model.txPhase == .stopping ? L("語音收尾中") :
                    model.txVoiceLayout?.voiceOnly == true ? L("純語音發射中") : L("影像已暫停，語音持續發射")
                TxWaveformView(bins: model.txWaveform, title: onAirMeta, detail: detail,
                               levelDb: model.voiceTxLevelDb, active: model.txPhase == .transmitting)
            } else if let voice = model.displayedTransmitVoiceLayout, voice.voiceOnly {
                let detail = model.txPhase == .starting ? L("準備發射") :
                    model.txPhase == .stopping ? L("語音收尾中") : L("純語音發射中")
                TxWaveformView(bins: model.txWaveform, title: voice.title, detail: detail,
                               levelDb: model.voiceTxLevelDb, active: model.txPhase == .transmitting)
            } else if let preview = model.txPreview {
                PixelImage(image: preview)
                    .accessibilityLabel(L("正在送出的畫面：壓縮後對方會看到的 %@ 影像", "\(preview.width)×\(preview.height)"))
            } else {
                placeholder(L("準備發射"), L("正在處理第一張畫面"))
            }
        } else if let frame = model.displayedFrame {
            PixelImage(image: frame.image)
                .accessibilityLabel(L("收到的畫面：%@ 傳來的 %@ 影像", frame.callsign, "\(frame.image.width)×\(frame.image.height)"))
                .overlay(alignment: .topLeading) {
                    if model.settings.showFrameSNR { SNRBadge(frame: frame) }
                }
        } else if let layout = model.receivedPureVoice {
            PureVoiceWaterfallView(image: model.waterfall, layout: layout,
                                   synced: model.voiceRxSynced, tuning: model.voiceRxTuning)
        } else {
            placeholder(L("等待訊號"), L("偵測到同步訊號後會自動解碼並顯示畫面"))
        }
    }

    private func placeholder(_ title: String, _ detail: String) -> some View {
        ZStack {
            Theme.placeholder
            VStack(spacing: 6) {
                Text(title).font(Theme.ui(17, .semibold)).foregroundColor(Theme.secondary)
                Text(detail).font(Theme.ui(12)).foregroundColor(Theme.tertiary)
            }
            .multilineTextAlignment(.center)
            .padding(24)
        }
    }

    @ViewBuilder private var infoBar: some View {
        HStack(spacing: 12) {
            if model.txPhase != .idle {
                title(model.settings.callsign, onAirMeta, tag: model.picturePaused ? nil : model.onAirContactTag)
                Spacer(minLength: 0)
                Text(onAirNote).font(Theme.ui(12)).foregroundColor(Theme.secondary).lineLimit(1)
            } else if let frame = model.displayedFrame {
                // 視窗窄（或別的語言字比較長）的時候放不下完整的說明與兩顆按鈕：先改用精簡的寫法
                // （按鈕不帶圖示與張數，說明不寫「中等」那一段），再放不下就讓按鈕只剩圖示
                let count = model.videoExportCount
                ViewThatFits(in: .horizontal) {
                    received(frame, sequence: count, level: .full)
                    received(frame, sequence: count, level: .compact)
                    received(frame, sequence: count, level: .iconsOnly)
                }
            } else if model.receivedPureVoice != nil {
                HStack(spacing: 8) {
                    if let snr = model.voiceRxSnrDb {
                        Text(L("訊雜比") + "  " + AppModel.dbText(snr)).font(Theme.mono(13, .medium)).foregroundColor(Theme.text)
                        if let offset = model.voiceRxTuning?.offsetText {
                            Text("· " + offset).font(Theme.mono(12)).foregroundColor(Theme.secondary)
                        }
                    } else {
                        Text(L("訊雜比") + "  —").foregroundColor(Theme.secondary)
                    }
                }
                .lineLimit(1)
                .frame(height: 28)
                Spacer(minLength: 0)
                if model.choosingFrames {
                    saveVideoButton(count: model.videoExportCount, level: .full)
                }
            } else {
                Text(L("尚未收到畫面")).foregroundColor(Theme.secondary).frame(height: 28)
                Spacer(minLength: 0)
                ViewThatFits(in: .horizontal) {
                    ForEach([InfoBarLevel.full, .compact, .iconsOnly], id: \.self) { level in
                        HStack(spacing: 8) {
                            videoLabel(count: 0, enabled: false, level: level).modifier(DisabledSmallButton())
                            saveLabel(level: level).modifier(DisabledSmallButton())
                        }
                        .fixedSize()
                    }
                }
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 9)
    }

    /// 資訊列的三種寫法，由完整到精簡
    private enum InfoBarLevel: Hashable {
        case full        // 按鈕有圖示、文字與張數，說明完整
        case compact     // 按鈕只有文字，說明不寫模式的「中等」那一段
        case iconsOnly   // 按鈕只有圖示（文字在滑鼠提示與輔助使用的說明裡）
    }

    /// 收到畫面時的資訊列：左邊是呼號與說明，右邊是「儲存影片」「儲存圖片」。
    private func received(_ frame: AppModel.ReceivedFrame, sequence count: Int, level: InfoBarLevel) -> some View {
        HStack(spacing: 12) {
            title(frame.callsign.isEmpty ? "—" : frame.callsign, meta(frame, compact: level != .full), tag: frame.contactTag)
            Spacer(minLength: 0)
            HStack(spacing: 8) {
                saveVideoButton(count: count, level: level)
                Button {
                    model.saveDisplayedFrame()
                } label: {
                    saveLabel(level: level)
                }
                .buttonStyle(SmallButtonStyle())
                .help(level == .iconsOnly ? L("儲存圖片") : "")
                .accessibilityLabel(L("儲存圖片"))
            }
            .fixedSize()   // 還是放不下時，縮短的是左邊的說明，不是按鈕
        }
    }

    private func saveLabel(level: InfoBarLevel) -> some View {
        HStack(spacing: 6) {
            if level != .compact { Icon(kind: .download, width: 14, height: 14) }
            if level != .iconsOnly { Text(L("儲存圖片")) }
        }
    }

    /// 「儲存影片」：把主畫面這一張所在的那一段（同一個呼號、一張接一張，空檔不到 10 秒）串成一個 .mp4。只有一張時不能按。
    @ViewBuilder private func saveVideoButton(count: Int, level: InfoBarLevel) -> some View {
        let enabled = model.canExportVideo
        if enabled {
            Button {
                model.saveDisplayedSequence()
            } label: {
                videoLabel(count: count, enabled: true, level: level)
            }
            .buttonStyle(SmallButtonStyle())
            .help(model.choosingFrames ? L("按接收順序匯出所選畫面") :
                  L("把這一段連續收到的 %d 張串成影片檔（.mp4）：同一個呼號，兩張之間的空檔不到 %d 秒", count, Int(AppModel.sequenceGapSeconds)))
            .accessibilityLabel(model.choosingFrames ? L("儲存所選影片") : L("儲存影片，這一段有 %d 張", count))
        } else {
            videoLabel(count: count, enabled: false, level: level)
                .modifier(DisabledSmallButton())
                .help(model.exportingVideo ? L("正在存影片檔") : model.choosingFrames ? L("選取要匯出的畫面") :
                      L("這一張前後沒有連續收到的畫面：同一個呼號、空檔不到 %d 秒的才能串成影片", Int(AppModel.sequenceGapSeconds)))
                .accessibilityLabel(model.exportingVideo ? L("正在儲存影片") : model.choosingFrames ? L("選取要匯出的畫面") : L("儲存影片：這一段只有一張，不能存"))
        }
    }

    private func videoLabel(count: Int, enabled: Bool, level: InfoBarLevel) -> some View {
        HStack(spacing: 6) {
            if level != .compact { Icon(kind: .videoFile, width: 14, height: 14, lineWidth: 1.4, color: enabled ? nil : Theme.tertiary) }
            if level != .iconsOnly { Text(model.exportingVideo ? L("儲存中…") : model.choosingFrames ? L("儲存所選影片") : L("儲存影片")) }
            if enabled, level == .full { Text(L("%d 張", count)).font(Theme.mono(12)).foregroundColor(Theme.secondary) }
        }
    }

    private func title(_ callsign: String, _ meta: String, tag: ContactTag?) -> some View {
        HStack(alignment: .firstTextBaseline, spacing: 12) {
            Text(callsign).font(Theme.mono(20, .semibold)).tracking(0.4).lineLimit(1).fixedSize()
            if let tag {
                Text(tag.text).font(Theme.mono(12, .semibold)).foregroundColor(Theme.text)
                    .lineLimit(1).fixedSize(horizontal: true, vertical: false)
            }
            Text(meta).font(Theme.ui(12)).foregroundColor(Theme.secondary).lineLimit(1).truncationMode(.tail)
        }
        .frame(height: 28)
    }

    private func meta(_ frame: AppModel.ReceivedFrame, compact: Bool) -> String {
        let mode = Modes.find(frame.modeID)
        var parts = [(compact ? mode?.name : mode?.label) ?? L("模式 %d", frame.modeID)]
        if frame.sequence >= 0 { parts.append(L("第 %d 張", frame.sequence + 1)) }
        if frame.hqGroups > 0 { parts.append(L("已收 %d/%d 組", frame.hqReceived, frame.hqGroups)) }
        parts.append(AppModel.timeText(frame.time))
        return parts.joined(separator: " · ")
    }

    private var onAirMeta: String {
        if model.switchingPauseVoice { return L("切換語音中…") }
        if model.picturePaused { return model.txVoiceLayout?.title ?? VoiceLayout.voiceOnlyV2.title }
        if let layout = model.displayedTransmitVoiceLayout, layout.voiceOnly { return layout.title }
        var parts = [model.txMode?.label ?? ""]
        if model.txFrameNumber > 0 { parts.append(L("第 %d 張", model.txFrameNumber)) }
        return parts.joined(separator: " · ")
    }

    private var onAirNote: String {
        if model.switchingPauseVoice || model.picturePaused || model.displayedTransmitVoiceLayout?.voiceOnly == true {
            return (model.displayedTransmitVoiceLayout ?? model.settings.voiceOnlyLayout).voiceBandText
        }
        return model.txPreview == nil ? "" : L("對方收到的樣子（沒有雜訊時）")
    }
}

/// 停用的小按鈕外觀（尚未收到畫面時的「儲存圖片」）。
private struct DisabledSmallButton: ViewModifier {
    func body(content: Content) -> some View {
        content
            .foregroundColor(Theme.tertiary)
            .padding(.horizontal, 12)
            .frame(height: 28)
            .background(RoundedRectangle(cornerRadius: 6).fill(Theme.disabledFill))
            .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(Theme.separator, lineWidth: 1))
    }
}

/// 訊號面板；發射中換成發射面板。
struct StatusPanel: View {
    @EnvironmentObject var model: AppModel

    var body: some View {
        VStack(spacing: 0) {
            if model.txPhase != .idle { transmitting } else { receiving }
        }
        .padding(12)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background(RoundedRectangle(cornerRadius: 8).fill(Theme.panel))
    }

    private var dash: some View { Text("—").foregroundColor(Theme.tertiary) }

    @ViewBuilder private var receiving: some View {
        let voice = model.voiceRxSynced && (model.receivedPureVoice != nil || !model.synced)
        header(L("訊號")) {
            if model.synced || voice {
                Circle().fill(Theme.rx).frame(width: 6, height: 6)
                Text(L("已同步")).foregroundColor(Theme.rx)
            } else {
                Circle().strokeBorder(Theme.secondary, lineWidth: 1).frame(width: 6, height: 6)
                Text(L("搜尋同步訊號中")).foregroundColor(Theme.secondary)
            }
        }
        row(L("訊雜比")) {
            if let snr = voice ? model.voiceRxSnrDb : model.snrDb { Text(AppModel.dbText(snr)).font(Theme.mono(15, .semibold)) } else { dash }
        }
        row(L("頻率偏移")) {
            if voice, let value = model.voiceRxTuning?.offsetText {
                Text(value).font(Theme.mono(13))
            } else if !voice, let offset = model.offsetHz {
                let value = Int(offset.rounded())
                Text((value < 0 ? "−\(-value)" : "+\(value)") + " Hz").font(Theme.mono(13))
            } else {
                dash
            }
        }
        row(voice ? L("語音模式") : L("模式（自動偵測）")) {
            if voice { Text(model.receivedPureVoice?.title ?? L("影像＋語音")) }
            else if let id = model.rxModeID { Text(Modes.find(id)?.label ?? L("模式 %d", id)) } else { dash }
        }
        row(L("上一張")) {
            switch model.lastResult {
            case .ok: Text(L("解碼成功"))
            case .failed: Text(L("解碼失敗")).foregroundColor(Theme.tx)
            case .modelMissing: Text(L("模型不符")).foregroundColor(Theme.tx)
            case .none: dash
            }
        }
        Spacer(minLength: 0)
    }

    @ViewBuilder private var transmitting: some View {
        header(L("發射")) {
            Circle().fill(Theme.tx).frame(width: 6, height: 6)
            Text(pttText).foregroundColor(Theme.tx)
        }
        row(L("已發射")) { Text(AppModel.clock(model.txElapsed)).font(Theme.mono(15, .semibold)) }
        if let layout = model.displayedTransmitVoiceLayout, layout.voiceOnly {
            row(L("語音模式")) { Text(layout.title) }
        } else {
            row(L("已送出")) { Text(L("%d 張", model.txFramesSent)) }
            row(L("模式")) { Text(model.txMode?.label ?? "") }
        }
        row(L("接收")) { Text(L("暫停，停止發射後自動恢復")) }
        Spacer(minLength: 0)
    }

    private var pttText: String {
        if model.txPhase == .starting { return L("準備中") }
        return model.settings.pttMode == .none ? L("發射中（VOX）") : L("PTT 已按下")
    }

    private func header<Indicator: View>(_ title: String, @ViewBuilder indicator: () -> Indicator) -> some View {
        HStack(spacing: 12) {
            SectionTitle(title)
            Spacer(minLength: 0)
            HStack(spacing: 6) { indicator() }.font(Theme.ui(12))
        }
        .padding(.bottom, 8)
    }

    /// 面板比四列需要的高時，各列平分多出來的高度（每列最高 rowMaximum），不會全部空在底下。
    private func row<Value: View>(_ label: String, @ViewBuilder value: () -> Value) -> some View {
        HStack(spacing: 12) {
            // 別的語言的名稱比較長：寧可字縮小一點，也不要折成兩行把這一列撐高
            Text(label).font(Theme.ui(12)).foregroundColor(Theme.secondary).lineLimit(1).minimumScaleFactor(0.8)
            Spacer(minLength: 0)
            value().lineLimit(1).layoutPriority(1)
        }
        .frame(minHeight: StatusPanel.rowMinimum, maxHeight: StatusPanel.rowMaximum)
        .overlay(alignment: .top) { Rectangle().fill(Theme.separator).frame(height: 1) }
    }

    static let rowMinimum: CGFloat = 31
    static let rowMaximum: CGFloat = 44
    /// 面板放得下標題與四列的最小高度：上下各 12 的留白、標題 26、四列各 31
    static let minimumHeight: CGFloat = 24 + 26 + 4 * rowMinimum
}

/// 最近收到的縮圖：三張一列、最新的排最前面，點了就換到主畫面。
/// 一次看得到兩列，更早的往下捲；留在記憶體裡的張數見 AppModel.historyLimit。
struct RecentPanel: View {
    @EnvironmentObject var model: AppModel
    @State private var pendingClear: Set<UUID>?
    /// 每張縮圖的寬度（由外面依欄寬與可用的高度算好）
    let thumbnailWidth: CGFloat
    /// 不捲動時看得到幾張
    static let visibleCount = 6
    /// 選取框的寬度，也是捲動區域往外多佔的距離
    private static let ringInset: CGFloat = 2

    var body: some View {
        // 看得到的列數：三張以內一列，更多就是兩列（外面的 MainColumn.Metrics 用同樣的規則算高度）
        let rows: CGFloat = model.history.count > 3 ? 2 : 1
        VStack(alignment: .leading, spacing: 10) {
            HStack(spacing: 8) {
                SectionTitle(L("最近收到"))
                    .fixedSize()
                if !model.choosingFrames && model.history.count > RecentPanel.visibleCount {
                    // 捲軸會佔掉縮圖的寬度，所以不顯示；還有更多張這件事寫在標題旁邊
                    Text(L("共 %d 張，往下捲看更早的", model.history.count))
                        .font(Theme.ui(12))
                        .foregroundColor(Theme.tertiary)
                        .lineLimit(1)
                        .frame(height: 18)
                }
                Spacer(minLength: 0)
                if model.choosingFrames {
                    Menu(L("已選 %d 張", model.chosenFrameIDs.count)) {
                        Button(L("全選")) { model.chooseAllFrames() }
                        Button(L("清除選取")) { model.clearChosenFrames() }
                        Divider()
                        Button(L("儲存所選影片")) { model.saveDisplayedSequence() }.disabled(!model.canExportVideo)
                    }
                    .fixedSize()
                    Button(L("取消")) { model.setChoosingFrames(false) }
                } else if !model.history.isEmpty {
                    Button(L("清除…")) { pendingClear = Set(model.history.map(\.id)) }
                        .disabled(!model.canClearRecent)
                        .fixedSize()
                    Button(L("選取")) { model.setChoosingFrames(true) }
                        .fixedSize()
                }
            }
            .controlSize(.small)
            if model.history.isEmpty {
                VStack(spacing: 6) {
                    Text(L("收到的畫面會依時間排在這裡"))
                    Text(L("錄下來的訊號可以拖進視窗解碼"))
                }
                    .font(Theme.ui(12))
                    .foregroundColor(Theme.tertiary)
                    .multilineTextAlignment(.center)
                    .padding(16)
                    .frame(maxWidth: .infinity, minHeight: 190)
                    .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(Theme.separator, lineWidth: 1))
            } else {
                ScrollView(.vertical) {
                    LazyVGrid(columns: Array(repeating: GridItem(.fixed(thumbnailWidth), spacing: 8, alignment: .topLeading), count: 3),
                              alignment: .leading, spacing: 10) {
                        ForEach(model.history) { frame in thumbnail(frame) }
                    }
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(RecentPanel.ringInset)
                }
                .scrollIndicators(.never)
                // 每一列是縮圖（4:3）加下面 18 的說明，列與列之間隔 10
                .frame(height: rows * (thumbnailWidth * 0.75 + 18) + (rows - 1) * 10 + 2 * RecentPanel.ringInset)
                // 「目前顯示中」的框畫在縮圖外面 2 點。捲動的區域會裁掉超出去的東西，所以讓它往四邊各多佔 2 點、
                // 裡面的內容再縮回來：縮圖的位置不變，框也不會被裁掉。
                .padding(-RecentPanel.ringInset)
            }
        }
        .padding(12)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(RoundedRectangle(cornerRadius: 8).fill(Theme.panel))
        .alert(L("清除最近收到的所有圖片？"), isPresented: Binding(
            get: { pendingClear != nil },
            set: { if !$0 { pendingClear = nil } }
        ), presenting: pendingClear) { ids in
            Button(L("取消"), role: .cancel) {}
            Button(L("清除全部"), role: .destructive) { model.clearRecent(ids) }
        } message: { _ in
            Text(L("清除後無法復原。已儲存的檔案和等待確認時收到的新圖片會保留。"))
        }
        .onChange(of: model.canClearRecent) { _, allowed in
            if !allowed { pendingClear = nil }
        }
    }

    private func thumbnail(_ frame: AppModel.ReceivedFrame) -> some View {
        let shown = model.txPhase == .idle && model.isDisplayed(frame)
        let chosen = model.chosenFrameIDs.contains(frame.id)
        return Button {
            if model.choosingFrames { model.toggleChosenFrame(frame) } else { model.select(frame) }
        } label: {
            VStack(alignment: .leading, spacing: 4) {
                PixelImage(image: frame.image)
                    .frame(width: thumbnailWidth, height: thumbnailWidth * 0.75)
                    .overlay(alignment: .topLeading) {
                        if model.settings.showFrameSNR { SNRBadge(frame: frame, compact: true) }
                    }
                    .overlay(alignment: .bottomTrailing) {
                        if model.choosingFrames {
                            Image(systemName: chosen ? "checkmark.circle.fill" : "circle")
                                .foregroundStyle(.white, Theme.rx)
                                .background(Circle().fill(.black.opacity(0.65)))
                                .padding(3)
                        }
                    }
                    .clipShape(RoundedRectangle(cornerRadius: 2))
                    .outerRing((model.choosingFrames ? chosen : shown) ? Theme.rx : Color.clear, width: 2, radius: 2)
                HStack(spacing: 0) {
                    Text(AppModel.timeText(frame.time)).font(Theme.mono(11)).layoutPriority(1)
                    Spacer(minLength: 2)
                    // 縮圖很窄的時候（視窗縮到最小）放不下「模式 13」，只寫編號
                    Text(thumbnailWidth < 90 ? "\(frame.modeID)" : (Modes.find(frame.modeID)?.name ?? "")).font(Theme.ui(11))
                }
                .foregroundColor(Theme.secondary)
                .lineLimit(1)
                .minimumScaleFactor(0.75)   // 視窗縮到最小時縮圖只有 72 pt 寬，字要能縮一點
                .frame(width: thumbnailWidth, height: 14)
            }
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .accessibilityLabel(thumbnailDescription(frame, shown: shown))
        .accessibilityAddTraits(chosen ? .isSelected : [])
    }

    /// 給螢幕閱讀器的說明：什麼時候收到的、哪個模式、訊雜比，以及是不是主畫面顯示的那一張。
    private func thumbnailDescription(_ frame: AppModel.ReceivedFrame, shown: Bool) -> String {
        let time = AppModel.timeText(frame.time), mode = Modes.find(frame.modeID)?.name ?? "", snr = AppModel.snrText(frame.snrDb)
        return shown ? L("%@ 收到的畫面，%@，訊雜比 %@，目前顯示中", time, mode, snr) : L("%@ 收到的畫面，%@，訊雜比 %@", time, mode, snr)
    }
}

struct SignalRecordingMenu: View {
    @ObservedObject var model: AppModel

    var body: some View {
        Menu(model.signalFiles.isEmpty ? L("訊號錄音") : L("訊號錄音中")) {
            Button(model.signalFiles[false] == nil ? L("錄製接收訊號 WAV…") : L("停止錄製接收訊號")) {
                model.signalRecordingAction(transmit: false)
            }
            Button(model.signalFiles[true] == nil ? L("錄製發射訊號 WAV…") : L("停止錄製發射訊號")) {
                model.signalRecordingAction(transmit: true)
            }
        }
        .disabled(!model.live)
    }
}

/// 音訊頻譜的瀑布圖，0–3 kHz，最新的在上面。
struct SpectrumSection: View {
    @EnvironmentObject var model: AppModel

    var body: some View {
        let onAir = model.txPhase != .idle
        VStack(spacing: 8) {
            HStack(spacing: 16) {
                HStack(alignment: .firstTextBaseline, spacing: 12) {
                    // 視窗窄、字長的語言放不下時，只縮後面那句說明（標題、按鈕與音量的字都不縮、不折行）
                    SectionTitle(L("音訊頻譜 0–3 kHz")).fixedSize()
                    Text(onAir ? L("發射中顯示送出的訊號") : L("白線之間是訊號頻帶 352–2648 Hz"))
                        .font(Theme.ui(12))
                        .foregroundColor(Theme.tertiary)
                        .lineLimit(1)
                }
                Spacer(minLength: 0)
                SignalRecordingMenu(model: model)
                    .controlSize(.small)
                    .fixedSize()
                if !onAir {
                    // 錄下來的訊號也可以拿來解（拖進視窗也可以）：解的時候這裡顯示的就是錄音檔裡的訊號
                    Button(L("解碼錄音檔…")) { model.chooseRecordings() }
                        .controlSize(.small)
                        .fixedSize()
                        .disabled(model.decodingRecording)
                        .help(L("把錄下來的訊號（電台 SD 卡、網路 SDR 錄的 WAV 等）當成收到的音訊解碼。錄音檔也可以直接拖進視窗。"))
                }
                HStack(spacing: 8) {
                    Text(onAir ? L("輸出音量") : L("輸入音量")).fixedSize()
                    if onAir {
                        LevelBar(fraction: AppModel.levelFraction(model.settings.outputLevelDb, floor: -40), color: Theme.tx).frame(width: 120)
                        Text(AppModel.dbText(model.settings.outputLevelDb)).font(Theme.mono(12)).foregroundColor(Theme.text)
                    } else {
                        LevelBar(fraction: AppModel.levelFraction(model.inputLevelDb), color: Theme.rx).frame(width: 120)
                        Text(model.inputLevelDb > -119 ? AppModel.dbText(model.inputLevelDb) : "—").font(Theme.mono(12)).foregroundColor(Theme.text)
                    }
                }
                .font(Theme.ui(12))
                .foregroundColor(Theme.secondary)
            }
            .frame(minHeight: 20)

            WaterfallView(image: model.waterfall)
                .frame(maxWidth: .infinity, maxHeight: .infinity)
                .frame(minHeight: 140)

            FrequencyAxis().frame(height: 16)
        }
    }
}

struct WaterfallView: View {
    let image: CGImage?

    var body: some View {
        GeometryReader { geo in
            ZStack(alignment: .topLeading) {
                Theme.waterfall
                if let image {
                    // 一列一個點高，貼齊上緣；超出的部分裁掉
                    Image(decorative: image, scale: 1)
                        .resizable()
                        .interpolation(.low)
                        .frame(width: geo.size.width, height: CGFloat(image.height))
                        .accessibilityLabel(L("音訊的頻譜瀑布圖，最新的在上方"))
                }
                // 訊號頻帶的兩條邊界
                ForEach([NBTV.bandLowHz, NBTV.bandHighHz], id: \.self) { hz in
                    Rectangle().fill(Color.white.opacity(0.6))
                        .frame(width: 1, height: geo.size.height)
                        .offset(x: geo.size.width * CGFloat(hz / NBTV.spectrumMaxHz))
                        .accessibilityHidden(true)
                }
            }
            .frame(width: geo.size.width, height: geo.size.height, alignment: .topLeading)
            .clipped()
        }
        .clipShape(RoundedRectangle(cornerRadius: 6))
    }
}

struct FrequencyAxis: View {
    var body: some View {
        GeometryReader { geo in
            ZStack {
                Text("0").frame(maxWidth: .infinity, alignment: .leading)
                ForEach(1..<6, id: \.self) { index in
                    Text(String(index * 500)).position(x: geo.size.width * CGFloat(index) / 6, y: 8)
                }
                Text("3000 Hz").frame(maxWidth: .infinity, alignment: .trailing)
            }
            .font(Theme.mono(11))
            .foregroundColor(Theme.tertiary)
        }
        .accessibilityHidden(true)
    }
}

/// 純語音接收模式的主畫面：放大顯示瀑布圖，標示目前語音模式的名目頻段（V1: 728–2228 Hz、V2: 1031–1906 Hz）。
struct PureVoiceWaterfallView: View {
    let image: CGImage?
    let layout: VoiceLayout
    let synced: Bool
    let tuning: VoiceTuning?

    private static let axisHeight: CGFloat = 22

    var body: some View {
        GeometryReader { geo in
            let w = geo.size.width
            let h = geo.size.height
            let fallH = max(0, h - Self.axisHeight)
            let xLow = w * CGFloat(layout.voiceLowHz / NBTV.spectrumMaxHz)
            let xHigh = w * CGFloat(layout.voiceHighHz / NBTV.spectrumMaxHz)

            ZStack(alignment: .topLeading) {
                Theme.waterfall
                if let image {
                    Image(decorative: image, scale: 1)
                        .resizable()
                        .interpolation(.low)
                        .frame(width: w, height: CGFloat(image.height))
                }
                // 500 Hz 垂直格線
                ForEach(1..<6, id: \.self) { index in
                    Rectangle()
                        .fill(Color.white.opacity(0.08))
                        .frame(width: 1, height: fallH)
                        .offset(x: w * CGFloat(index) / 6)
                }
                // 語音通帶標示（半透明底色＋左右兩條青色界線）
                Rectangle()
                    .fill(Theme.rx.opacity(synced ? 0.10 : 0.055))
                    .frame(width: max(0, xHigh - xLow), height: fallH)
                    .offset(x: xLow)
                ForEach(0..<2, id: \.self) { edge in
                    Rectangle()
                        .fill(Theme.rx.opacity(synced ? 0.85 : 0.68))
                        .frame(width: synced ? 1.5 : 1, height: fallH)
                        .offset(x: edge == 0 ? xLow : xHigh)
                }
                // 底部頻率刻度條（固定對齊可視區域底緣，不跟著 512 列的瀑布圖往下跑）
                ZStack {
                    Rectangle().fill(Theme.waterfall.opacity(0.84))
                    VStack(spacing: 0) {
                        Rectangle().fill(Color.white.opacity(0.10)).frame(height: 1)
                        Spacer(minLength: 0)
                    }
                    ZStack {
                        Text("0").frame(maxWidth: .infinity, alignment: .leading).padding(.leading, 6)
                        ForEach(1..<6, id: \.self) { index in
                            Text(String(index * 500))
                                .position(x: w * CGFloat(index) / 6, y: Self.axisHeight / 2)
                        }
                        Text("3000 Hz").frame(maxWidth: .infinity, alignment: .trailing).padding(.trailing, 6)
                    }
                    .font(Theme.mono(10.5))
                    .foregroundColor(Theme.secondary)
                }
                .frame(width: w, height: Self.axisHeight)
                .offset(y: fallH)
                // 頂部半透明狀態膠囊
                HStack(spacing: 8) {
                    HStack(spacing: 6) {
                        if synced {
                            Circle().fill(Theme.rx).frame(width: 6, height: 6)
                        } else {
                            Circle().strokeBorder(Theme.secondary, lineWidth: 1.2).frame(width: 6, height: 6)
                        }
                        Text(layout.title).font(Theme.ui(12, .semibold)).foregroundColor(Theme.text).fixedSize()
                        Text("·").foregroundColor(Theme.tertiary)
                        Text(statusText).font(Theme.ui(12)).foregroundColor(statusColor).lineLimit(1)
                    }
                    .padding(.horizontal, 9)
                    .padding(.vertical, 5)
                    .background(RoundedRectangle(cornerRadius: 5).fill(Color.black.opacity(0.68)))
                    .overlay(RoundedRectangle(cornerRadius: 5).strokeBorder(synced ? Theme.rx.opacity(0.55) : Color.white.opacity(0.14), lineWidth: 1))

                    Spacer(minLength: 4)

                    Text(layout.voiceBandText)
                        .font(Theme.mono(11, .medium))
                        .foregroundColor(Theme.rx)
                        .lineLimit(1)
                        .fixedSize()
                        .padding(.horizontal, 8)
                        .padding(.vertical, 5)
                        .background(RoundedRectangle(cornerRadius: 5).fill(Color.black.opacity(0.62)))
                        .overlay(RoundedRectangle(cornerRadius: 5).strokeBorder(Theme.rx.opacity(0.32), lineWidth: 1))
                }
                .padding(10)
                .frame(width: w)
            }
            .frame(width: w, height: h, alignment: .topLeading)
            .clipped()
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("\(layout.title)，\(statusText)，\(L("音訊的頻譜瀑布圖，最新的在上方"))")
    }

    private var statusText: String {
        if synced { return L("收到語音") }
        if let tuning { return tuning.detail }
        return L("等待訊號")
    }

    private var statusColor: Color {
        if synced { return Theme.rx }
        if tuning != nil { return Theme.tx }
        return Theme.secondary
    }
}

/// 純語音（或暫停影像）發射模式的主畫面：即時捲動的語音調變波形示波器。
struct TxWaveformView: View {
    let bins: [TxWaveformBin]
    let title: String
    let detail: String
    let levelDb: Double?
    let active: Bool

    private static let clipColor = Color(hex: 0xFF6B57)

    var body: some View {
        ZStack(alignment: .top) {
            Canvas(opaque: true, rendersAsynchronously: false) { context, size in
                let w = size.width
                let h = size.height
                context.fill(Path(CGRect(origin: .zero, size: size)), with: .color(Theme.waterfall))

                let midY = h * 0.53
                let amp = h * 0.35

                // 時間格線（4 等分）
                var vGrid = Path()
                for i in 1..<4 {
                    let x = w * CGFloat(i) / 4
                    vGrid.move(to: CGPoint(x: x, y: 0))
                    vGrid.addLine(to: CGPoint(x: x, y: h))
                }
                context.stroke(vGrid, with: .color(Color.white.opacity(0.05)), lineWidth: 1)

                // 振幅參考線（±1.0、±0.5、0）
                for (level, opacity) in [(1.0, 0.06), (0.5, 0.08), (-0.5, 0.08), (-1.0, 0.06)] {
                    var line = Path()
                    let y = midY - CGFloat(level) * amp
                    line.move(to: CGPoint(x: 0, y: y))
                    line.addLine(to: CGPoint(x: w, y: y))
                    context.stroke(line, with: .color(Color.white.opacity(opacity)), lineWidth: 1)
                }
                var centerLine = Path()
                centerLine.move(to: CGPoint(x: 0, y: midY))
                centerLine.addLine(to: CGPoint(x: w, y: midY))
                context.stroke(centerLine, with: .color(Color.white.opacity(0.16)), lineWidth: 1)

                let total = TxWaveformBuffer.binCount
                if bins.isEmpty {
                    context.stroke(centerLine, with: .color(Theme.tx.opacity(active ? 0.65 : 0.35)), lineWidth: 1.5)
                } else {
                    let count = min(bins.count, total)
                    let startBin = bins.count - count
                    let offset = total - count
                    let step = total > 1 ? w / CGFloat(total - 1) : w

                    // 左側尚無資料的區段畫一條平靜的橘色基準線
                    if offset > 0 {
                        var lead = Path()
                        lead.move(to: CGPoint(x: 0, y: midY))
                        lead.addLine(to: CGPoint(x: CGFloat(offset) * step, y: midY))
                        context.stroke(lead, with: .color(Theme.tx.opacity(0.45)), lineWidth: 1.2)
                    }

                    // 峰值外包絡與 RMS 核心帶
                    var peakPoly = Path()
                    var rmsPoly = Path()
                    var topTrace = Path()
                    var bottomTrace = Path()
                    var clips = Path()

                    for i in 0..<count {
                        let bin = bins[startBin + i]
                        let x = CGFloat(offset + i) * step
                        let hi = CGFloat(max(-1, min(1, bin.high)))
                        let lo = CGFloat(max(-1, min(1, bin.low)))
                        let rms = CGFloat(max(0, min(1, bin.rms)))
                        let yHi = midY - hi * amp
                        let yLo = midY - lo * amp
                        let yRmsHi = midY - rms * amp

                        if i == 0 {
                            peakPoly.move(to: CGPoint(x: x, y: yHi))
                            rmsPoly.move(to: CGPoint(x: x, y: yRmsHi))
                            topTrace.move(to: CGPoint(x: x, y: yHi))
                            bottomTrace.move(to: CGPoint(x: x, y: yLo))
                        } else {
                            peakPoly.addLine(to: CGPoint(x: x, y: yHi))
                            rmsPoly.addLine(to: CGPoint(x: x, y: yRmsHi))
                            topTrace.addLine(to: CGPoint(x: x, y: yHi))
                            bottomTrace.addLine(to: CGPoint(x: x, y: yLo))
                        }
                        if max(abs(bin.high), abs(bin.low)) >= 0.95 {
                            clips.move(to: CGPoint(x: x, y: yHi))
                            clips.addLine(to: CGPoint(x: x, y: yLo))
                        }
                    }
                    for i in stride(from: count - 1, through: 0, by: -1) {
                        let bin = bins[startBin + i]
                        let x = CGFloat(offset + i) * step
                        let lo = CGFloat(max(-1, min(1, bin.low)))
                        let rms = CGFloat(max(0, min(1, bin.rms)))
                        peakPoly.addLine(to: CGPoint(x: x, y: midY - lo * amp))
                        rmsPoly.addLine(to: CGPoint(x: x, y: midY + rms * amp))
                    }
                    peakPoly.closeSubpath()
                    rmsPoly.closeSubpath()

                    context.fill(peakPoly, with: .color(Theme.tx.opacity(0.24)))
                    context.fill(rmsPoly, with: .color(Theme.tx.opacity(0.42)))
                    context.stroke(topTrace, with: .color(Theme.tx), lineWidth: 1.4)
                    context.stroke(bottomTrace, with: .color(Theme.tx), lineWidth: 1.4)
                    if !clips.isEmpty {
                        context.stroke(clips, with: .color(Self.clipColor.opacity(0.9)), lineWidth: max(1.5, step))
                    }
                }

                // 右側極淡刻度（放在參考線上方一點，避免被基準線橫穿）
                let tickStyle = Theme.mono(10)
                let tickColor = Theme.tertiary.opacity(0.55)
                context.draw(Text("+1").font(tickStyle).foregroundColor(tickColor), at: CGPoint(x: w - 6, y: midY - amp - 2), anchor: .bottomTrailing)
                context.draw(Text("0").font(tickStyle).foregroundColor(tickColor), at: CGPoint(x: w - 6, y: midY - 2), anchor: .bottomTrailing)
                context.draw(Text("−1").font(tickStyle).foregroundColor(tickColor), at: CGPoint(x: w - 6, y: midY + amp + 2), anchor: .topTrailing)
            }

            // 頂部半透明狀態膠囊與麥克風電平
            HStack(spacing: 8) {
                HStack(spacing: 6) {
                    Circle().fill(Theme.tx).frame(width: 6, height: 6)
                    Text(title).font(Theme.ui(12, .semibold)).foregroundColor(Theme.text).fixedSize()
                    if !detail.isEmpty {
                        Text("·").foregroundColor(Theme.tertiary)
                        Text(detail).font(Theme.ui(12)).foregroundColor(Theme.tx).lineLimit(1)
                    }
                }
                .padding(.horizontal, 9)
                .padding(.vertical, 5)
                .background(RoundedRectangle(cornerRadius: 5).fill(Color.black.opacity(0.70)))
                .overlay(RoundedRectangle(cornerRadius: 5).strokeBorder(Theme.tx.opacity(0.55), lineWidth: 1))

                Spacer(minLength: 4)

                if let db = levelDb, db > -119 {
                    let hot = db >= -3
                    HStack(spacing: 5) {
                        Text(L("麥克風")).font(Theme.ui(11)).foregroundColor(Theme.secondary)
                        Text(AppModel.dbText(db)).font(Theme.mono(11, .medium)).foregroundColor(hot ? Self.clipColor : Theme.text)
                    }
                    .lineLimit(1)
                    .fixedSize()
                    .padding(.horizontal, 8)
                    .padding(.vertical, 5)
                    .background(RoundedRectangle(cornerRadius: 5).fill(Color.black.opacity(0.65)))
                    .overlay(RoundedRectangle(cornerRadius: 5).strokeBorder(hot ? Self.clipColor.opacity(0.7) : Color.white.opacity(0.14), lineWidth: 1))
                }
            }
            .padding(10)
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(detail.isEmpty ? title : "\(title)，\(detail)")
    }
}
