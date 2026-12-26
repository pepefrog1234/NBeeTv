// 右側欄：發射來源（鏡頭、影片檔、圖片序列）、縮放方式、畫布（印在畫面上的字）、發射模式、輸出音量與發射按鈕。
import SwiftUI

struct SidePanel: View {
    @EnvironmentObject var model: AppModel
    @Environment(\.openWindow) private var openWindow
    /// 鍵盤的輸入焦點是不是在畫布的輸入框裡
    @FocusState private var canvasFocused: Bool
    @State private var editingQSY = false
    @State private var qsyKHz = ""

    var body: some View {
        VStack(spacing: 0) {
            GeometryReader { viewport in
                ScrollView(.vertical) {
                    SidebarSettingsLayout(viewportHeight: viewport.size.height) {
                        sourceAndModeControls.padding(16)
                    }
                }
            }
            transmitControls
                .padding(.horizontal, 16)
                .padding(.top, 12)
                .padding(.bottom, 16)
        }
        .background(Theme.aside)
    }

    private var sourceAndModeControls: some View {
        VStack(alignment: .leading, spacing: 12) {
            if model.displayedTransmitVoiceLayout?.voiceOnly == true {
                SectionTitle(L("發射來源"))
                Label(L("語音用的麥克風：%@", model.microphoneName), systemImage: "mic")
                    .font(Theme.ui(13)).fixedSize(horizontal: false, vertical: true)
                voiceStatus
            } else {
                pictureSourceAndModeControls
                if Voice.available { voiceRow.fixedSize(horizontal: false, vertical: true) }
            }
        }
        .frame(maxHeight: .infinity, alignment: .top)
    }

    private var pictureSourceAndModeControls: some View {
        let settings = model.settings
        return Group {
            SectionTitle(L("發射來源"))
            // 三個選項排一列：左右的留白比兩個選項時小一點，比較長的名稱（日文的「動画ファイル」）才放得下
            SegmentedControl(options: [(SourceKind.camera, L("鏡頭")), (SourceKind.video, L("影片檔")), (SourceKind.images, L("圖片序列"))],
                             selection: Binding(get: { settings.sourceKind }, set: { model.setSourceKind($0) }),
                             horizontalPadding: 6)
            switch settings.sourceKind {
            case .camera: cameraPicker
            case .video: videoPicker
            case .images: imagePicker
            }
            // 欄位不夠高時（視窗縮到最小、下面的說明又折成兩行）縮的是預覽，其他的控制元件都留著
            preview
            HStack(spacing: 12) {
                if settings.sourceKind == .video, model.videoName != nil {
                    CheckBox(isOn: Binding(get: { settings.loopVideo }, set: { settings.loopVideo = $0 }), title: L("循環播放"))
                        .help(L("沒有勾：按下發射才開始播放，播完自動停止發射。勾了：影片循環播放，要自己按停止。兩種都是每送一張取當下那一格"))
                } else if settings.sourceKind == .images, !model.imageFiles.isEmpty {
                    CheckBox(isOn: Binding(get: { settings.loopImages }, set: { settings.loopImages = $0 }), title: L("循環播放"))
                        .help(L("沒有勾：從預覽的這一張送到最後一張，每張送一次，送完自動停止發射。勾了：送完最後一張再從第一張開始，要自己按停止"))
                } else {
                    Text(L("縮放方式")).font(Theme.ui(12)).foregroundColor(Theme.secondary)
                }
                Spacer(minLength: 0)
                SegmentedControl(options: [(ScaleMode.fill, L("填滿")), (ScaleMode.fit, L("完整"))],
                                 selection: Binding(get: { settings.scaleMode }, set: { settings.scaleMode = $0 }),
                                 horizontalPadding: 14, fillWidth: false)
                    .accessibilityLabel(L("縮放方式"))
                    .help(L("縮放方式。填滿：把畫面放大到蓋滿，裁掉多出來的邊。完整：整個畫面都留著，上下或左右補黑邊"))
            }
            canvasRow
            Rectangle().fill(Theme.separator).frame(height: 1)
            SectionTitle(L("發射模式"))
            modeButton
            if Modes.find(settings.txModeID)?.adjustableGroups == true, !(settings.voiceEnabled && settings.voiceLayout == .hfSplitV2 && Voice.available) {
                HStack {
                    Text(L("每張組數")).font(Theme.ui(12)).foregroundColor(Theme.secondary)
                    Spacer()
                    Button {
                        showPopupMenu((4...11).map { count in
                            PopupItem(title: String(count), selected: count == settings.hqGroups) { settings.hqGroups = count }
                        })
                    } label: { PopupButtonLabel(title: String(settings.hqGroups)).fixedSize() }
                    .buttonStyle(.plain)
                    .disabled(model.txPhase != .idle)
                    .accessibilityLabel(L("每張組數"))
                    .accessibilityValue(String(settings.hqGroups))
                }
            }
            modeNote
        }
    }

    private var transmitControls: some View {
        VStack(alignment: .leading, spacing: 12) {
            // 放在捲動區外，短視窗也能看見。下面的發射按鈕不隨同步狀態移動。
            if model.voiceRxTuning != nil || model.visibleSpeakerWarning != nil {
                VStack(alignment: .leading, spacing: 4) {
                    if let tuning = model.voiceRxTuning {
                        Text(tuning.detail).foregroundColor(model.voiceRxSynced ? Theme.rx : Theme.tx)
                    }
                    if let warning = model.visibleSpeakerWarning {
                        Button { openWindow(id: "settings") } label: {
                            HStack(spacing: 4) {
                                Label(L("語音未播放，請檢查喇叭設定"), systemImage: "speaker.slash.fill")
                                Image(systemName: "chevron.right").accessibilityHidden(true)
                            }
                            .foregroundColor(Theme.tx)
                        }
                        .buttonStyle(.plain)
                        .help(warning)
                        .accessibilityHint(warning)
                    }
                }
                .font(Theme.ui(12, .medium))
                .fixedSize(horizontal: false, vertical: true)
            }
            if model.displayedTransmitVoiceLayout?.voiceOnly != true { tagControls }
            if model.canPausePicture || model.picturePausePending || model.picturePaused {
                picturePauseButton
            } else if Voice.available {
                voiceSwitcher
            }
            volumeRow
            transmitButton
            Text(buttonNote)
                .font(Theme.ui(12))
                .foregroundColor(Theme.secondary)
                .multilineTextAlignment(.center)
                .lineSpacing(3)
                .fixedSize(horizontal: false, vertical: true)   // 別的語言這一句比較長：折成兩行，不要截掉
                .frame(maxWidth: .infinity)
                .lineHeight()
        }
    }

    private var picturePauseButton: some View {
        let paused = model.picturePaused
        let title = model.switchingPauseVoice ? L("切換語音中…") :
            paused ? L("恢復影像") : model.picturePausePending ? L("影像暫停中…") : L("暫停影像")
        return Button(action: model.togglePicturePause) {
            Label(title, systemImage: paused ? "play.fill" : "pause.fill")
                .font(Theme.ui(13, .semibold))
                .foregroundColor(paused ? Theme.rx : Theme.text)
                .frame(maxWidth: .infinity).frame(height: 34)
                .background(RoundedRectangle(cornerRadius: 7).fill(paused ? Theme.rxPill : Theme.button))
                .overlay(RoundedRectangle(cornerRadius: 7).strokeBorder(paused ? Theme.rxPillRing : Theme.buttonRing))
                .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .disabled(!model.canPausePicture)
        .opacity(model.canPausePicture ? 1 : 0.65)
        .help(paused ? L("恢復影像") : pauseNote)
    }

    private var pauseNote: String {
        model.txMode?.progressive == true ? L("送完目前這一組後暫停影像") : L("送完這張後暫停影像")
    }

    /// 兩個主按鈕只選收發方式。箭頭可在影像模式預選下次要用的純語音版本。
    private var voiceSwitcher: some View {
        HStack(spacing: 2) {
            voiceSegment(false)
            voiceSegment(true)
        }
        .padding(2)
        .background(RoundedRectangle(cornerRadius: 8).fill(Theme.well))
        .disabled(!model.canSwitchVoice)
        .opacity(model.canSwitchVoice ? 1 : 0.65)
    }

    private func voiceSegment(_ pure: Bool) -> some View {
        let version = model.settings.voiceOnlyLayout
        let selected = (model.displayedTransmitVoiceLayout?.voiceOnly == true) == pure
        let title = pure ? version.title : L("影像")
        return HStack(spacing: 0) {
            Button { model.setVoiceOnly(pure) } label: {
                HStack(spacing: 5) {
                    Image(systemName: pure ? "mic.fill" : "photo")
                    Text(title).lineLimit(1).minimumScaleFactor(0.85)
                }
                .font(Theme.ui(13, selected ? .semibold : .regular))
                .frame(maxWidth: .infinity).frame(height: 30).contentShape(Rectangle())
            }
            .accessibilityLabel(title)
            .accessibilityAddTraits(selected ? .isSelected : [])
            if pure {
                Rectangle().fill(selected ? Theme.rxPillRing : Theme.buttonRing).frame(width: 1, height: 18)
                Button {
                    showPopupMenu([VoiceLayout.voiceOnlyV1, .voiceOnlyV2].map { layout in
                        PopupItem(title: layout.title, selected: version == layout) { model.setVoiceOnlyLayout(layout) }
                    })
                } label: {
                    Image(systemName: "chevron.down").font(Theme.ui(11, .semibold))
                        .frame(width: 30, height: 30).contentShape(Rectangle())
                }
                .accessibilityLabel(L("純語音版本"))
                .accessibilityValue(version.title)
                .help(L("純語音版本"))
            }
        }
        .buttonStyle(.plain)
        .foregroundColor(selected ? Theme.rx : Theme.secondary)
        .background(RoundedRectangle(cornerRadius: 6).fill(selected ? Theme.rxPill : Color.clear))
        .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(selected ? Theme.rxPillRing : Color.clear))
    }

    private var tagControls: some View {
        HStack(spacing: 6) {
            Text(L("通聯標記")).font(Theme.ui(12)).foregroundColor(Theme.secondary)
            Spacer(minLength: 0)
            tagButton("CQ", selected: model.txContactTag == .cq) { model.toggleContactTag(.cq) }
            tagButton("QSY…", selected: model.txContactTag?.isQSY == true) {
                if let tag = model.txContactTag, tag.isQSY {
                    model.toggleContactTag(tag)
                } else {
                    editingQSY = true
                }
            }
                .popover(isPresented: $editingQSY) {
                    VStack(alignment: .leading, spacing: 8) {
                        Text(L("QSY 頻率（kHz）")).font(Theme.ui(12))
                        Text(L("短波請填 USB 模式下的電台顯示頻率。")).font(Theme.ui(12)).foregroundStyle(Theme.secondary)
                        HStack {
                            TextField("7128.5", text: $qsyKHz).frame(width: 120).onSubmit(applyQSY)
                            Button(L("套用"), action: applyQSY).disabled(ContactTag.qsy(kHz: qsyKHz) == nil)
                        }
                    }.padding(12)
                }
            tagButton("73", selected: model.txContactTag == .seventyThree) { model.toggleContactTag(.seventyThree) }
        }
        .disabled(model.txPhase == .stopping)
        .help([model.txContactTag?.text, L("每張畫面都會重送選定的標記。再按一次即可取消。")].compactMap { $0 }.joined(separator: "\n"))
    }

    private func tagButton(_ label: String, selected: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(label).font(Theme.mono(12, .semibold))
                .padding(.horizontal, 9).frame(height: 24)
                .foregroundColor(selected ? Theme.txInk : Theme.text)
                .background(RoundedRectangle(cornerRadius: 5).fill(selected ? Theme.tx : Theme.button))
        }
        .buttonStyle(.plain)
        .accessibilityAddTraits(selected ? .isSelected : [])
    }

    private func applyQSY() {
        guard let tag = ContactTag.qsy(kHz: qsyKHz) else { return }
        model.toggleContactTag(tag)
        editingQSY = false
    }

    // MARK: 來源

    private var cameraPicker: some View {
        Button {
            model.refreshDevices()
            showPopupMenu(model.cameras.map { camera in
                PopupItem(title: camera.name, selected: camera.name == model.cameraName) { model.selectCamera(camera.id) }
            }, emptyTitle: L("（沒有鏡頭）"))
        } label: {
            PopupButtonLabel(title: model.cameraName, icon: .camera)
        }
        .buttonStyle(.plain)
        .accessibilityLabel(L("選擇鏡頭：%@", model.cameraName))
    }

    private var videoPicker: some View {
        filePicker(icon: .videoFile, name: model.videoName, placeholder: L("尚未選擇影片檔")) { model.chooseVideoFile() }
    }

    /// 圖片序列：框裡寫的是「下一張要送的」那個圖片檔（就是下面預覽的那一張）；「選擇…」換一批圖片。
    private var imagePicker: some View {
        filePicker(icon: .imageFile, name: model.nextImage?.lastPathComponent, placeholder: L("尚未選擇圖片")) { model.chooseImages() }
            .help(model.nextImage.map { L("下一張要送的圖片：%@", $0.path) } ?? L("選擇要依序發射的圖片，或選一個資料夾"))
    }

    /// 檔名的框加上「選擇…」鈕（影片檔與圖片序列共用）。
    private func filePicker(icon: IconKind, name: String?, placeholder: String, choose: @escaping () -> Void) -> some View {
        HStack(spacing: 8) {
            HStack(spacing: 8) {
                Icon(kind: icon, lineWidth: 1.4)
                Text(name ?? placeholder)
                    .foregroundColor(name == nil ? Theme.tertiary : Theme.text)
                    .lineLimit(1)
                    .truncationMode(.middle)
                    .frame(maxWidth: .infinity, alignment: .leading)
            }
            .padding(.horizontal, 10)
            .frame(height: 28)
            .background(RoundedRectangle(cornerRadius: 6).fill(Theme.disabledFill))
            .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(Theme.separator, lineWidth: 1))
            Button(L("選擇…"), action: choose)
                .buttonStyle(SmallButtonStyle())
        }
    }

    private var preview: some View {
        VStack(alignment: .leading, spacing: 6) {
            ZStack {
                Color.black
                if let image = model.sourcePreview {
                    PixelImage(image: image)
                        .accessibilityLabel(previewDescription)
                } else {
                    Text(model.sourceMessage ?? L("等待來源畫面"))
                        .font(Theme.ui(12))
                        .foregroundColor(Theme.tertiary)
                        .multilineTextAlignment(.center)
                        .padding(12)
                }
            }
            .aspectRatio(4.0 / 3.0, contentMode: .fit)
            .clipShape(RoundedRectangle(cornerRadius: 4))
            .frame(minHeight: 120)
            .frame(maxWidth: .infinity)   // 被壓矮的時候跟著變窄，留在欄位的中間

            if model.settings.sourceKind == .video, model.videoName != nil { videoControls }
            if model.settings.sourceKind == .images, !model.imageFiles.isEmpty { imageControls }

            Text(sourceCaption)
                .font(Theme.ui(12))
                .foregroundColor(Theme.secondary)
                .lineLimit(1)
                .lineHeight()
        }
    }

    // MARK: 畫布

    /// 畫布：發射前印在每一張畫面上的字。打開之後上面的預覽就是印好字的樣子。
    private var canvasRow: some View {
        let settings = model.settings
        return HStack(spacing: 8) {
            CheckBox(isOn: Binding(get: { settings.canvasEnabled }, set: { model.setCanvasEnabled($0) }), title: L("畫布"))
                .help(L("在送出去的每一張畫面上印字，例如「CQ %@」。上面的預覽就是送出去的樣子", settings.callsign.isEmpty ? L("呼號") : settings.callsign))
            TextField(L("要印的字"), text: Binding(get: { settings.canvasText },
                                              set: { settings.canvasText = String($0.prefix(CanvasLayer.maximumCharacters)) }))
                .textFieldStyle(.plain)
                .font(Theme.ui(13))
                .foregroundColor(settings.canvasEnabled ? Theme.text : Theme.tertiary)
                .padding(.horizontal, 8)
                .frame(height: 28)
                .frame(maxWidth: .infinity)
                .background(RoundedRectangle(cornerRadius: 6).fill(Theme.well))
                .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(canvasFocused ? Theme.rx : Theme.buttonRing, lineWidth: 1))
                .focused($canvasFocused)
                .onSubmit { canvasFocused = false }   // 按 Return 就離開輸入框，之後按到的鍵不會再改到這些字
                .accessibilityLabel(L("畫布要印的字"))
            SegmentedControl(options: [(CanvasPosition.top, L("上")), (CanvasPosition.bottom, L("下"))],
                             selection: Binding(get: { settings.canvasPosition }, set: { settings.canvasPosition = $0 }),
                             horizontalPadding: 9, fillWidth: false)
                .accessibilityLabel(L("字印在畫面的上緣或下緣"))
        }
    }

    private var previewDescription: String {
        let sent = model.txPictureSize.text   // 送出的大小跟著發射模式
        switch model.settings.sourceKind {
        case .camera: return L("鏡頭畫面縮成 %@ 後的預覽", sent)
        case .video: return L("影片目前這一格縮成 %@ 後的預覽", sent)
        case .images: return L("下一張要送的圖片縮成 %@ 後的預覽", sent)
        }
    }

    private var sourceCaption: String {
        // 送出的大小跟著發射模式：96×72，模式 4–7 與 15 是 192×144
        let sent = model.txPictureSize.text
        guard let size = model.sourceSize, model.sourcePreview != nil else { return L("來源 — → 送出 %@", sent) }
        return L("來源 %d×%d → 送出 %@", Int(size.width), Int(size.height), sent)
    }

    private var videoControls: some View {
        HStack(spacing: 8) {
            Button {
                model.toggleVideoPlayback()
            } label: {
                Icon(kind: model.videoPlaying ? .pause : .play, width: 12, height: 12)
                    .frame(width: 28, height: 28)
                    .background(RoundedRectangle(cornerRadius: 6).fill(Theme.button))
                    .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(Theme.buttonRing, lineWidth: 1))
                    .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .disabled(model.picturePaused || model.picturePausePending)
            .accessibilityLabel(model.videoPlaying ? L("暫停") : L("播放"))

            PlainSlider(value: Binding(get: { model.videoPosition }, set: { model.scrubVideo(to: $0, editing: true) }),
                        range: 0...max(model.videoDuration, 0.1),
                        onEditingChanged: { editing in if !editing { model.scrubVideo(to: model.videoPosition, editing: false) } })
                .accessibilityLabel(L("播放位置"))

            Text("\(AppModel.clock(model.videoPosition)) / \(AppModel.clock(model.videoDuration))")
                .font(Theme.mono(12))
                .foregroundColor(Theme.secondary)
        }
    }

    /// 圖片序列的位置：上一張、下一張、拖到第幾張，以及「第幾張／共幾張」。指的都是「下一張要送的」那一張。
    private var imageControls: some View {
        let count = model.imageFiles.count, index = model.imageIndex
        return HStack(spacing: 8) {
            HStack(spacing: 4) {
                stepButton(.previous, L("上一張圖片"), enabled: index > 0) { model.selectImage(index - 1) }
                stepButton(.next, L("下一張圖片"), enabled: index < count - 1) { model.selectImage(index + 1) }
            }
            if count > 1 {
                PlainSlider(value: Binding(get: { Double(model.imageIndex + 1) }, set: { model.selectImage(Int($0.rounded()) - 1) }),
                            range: 1...Double(count), step: 1)
                    .accessibilityLabel(L("下一張要送第幾張"))
                    .accessibilityValue("\(index + 1) / \(count)")
            } else {
                Spacer(minLength: 0)
            }
            Text("\(index + 1) / \(count)")
                .font(Theme.mono(12))
                .foregroundColor(Theme.secondary)
                .fixedSize()
        }
    }

    private func stepButton(_ icon: IconKind, _ title: String, enabled: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Icon(kind: icon, width: 12, height: 12, lineWidth: 1.6, color: enabled ? Theme.text : Theme.tertiary)
                .frame(width: 28, height: 28)
                .background(RoundedRectangle(cornerRadius: 6).fill(enabled ? Theme.button : Theme.disabledFill))
                .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(enabled ? Theme.buttonRing : Theme.separator, lineWidth: 1))
                .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .disabled(!enabled)
        .accessibilityLabel(title)
        .help(title)
    }

    // MARK: 模式與發射

    @ViewBuilder private var modeButton: some View {
        let label = panelMode?.label ?? ""
        if model.txPhase == .idle {
            Button {
                model.showModeMenu = true
            } label: {
                PopupButtonLabel(title: label)
            }
            .buttonStyle(.plain)
            .accessibilityLabel(L("選擇發射模式：%@", label))
            .popover(isPresented: Binding(get: { model.showModeMenu }, set: { model.showModeMenu = $0 }), arrowEdge: .leading) {
                ModeMenuView(selectedID: model.settings.txModeID, standalone: false, hqGroups: model.settings.hqGroups,
                             voiceLayout: model.requestedTransmitVoiceLayout, hfSplitSingleModes: model.settings.hfSplitSingleModes,
                             modelGeneration: model.settings.modelGeneration) { id in
                    model.settings.txModeID = id
                    model.showModeMenu = false
                }
            }
        } else {
            PopupButtonLabel(title: label, locked: true)
                .accessibilityLabel(L("發射模式：%@，發射中不能更換", label))
        }
    }

    private var panelMode: ModeInfo? {
        model.txPhase == .idle ? Modes.find(model.settings.txModeID) : model.txMode
    }

    private var modeNote: some View {
        VStack(alignment: .leading, spacing: 3) {
            if model.txPhase != .idle {
                Text(L("發射中不能更換模式；來源可以隨時切換，下一張生效"))
            } else if let mode = panelMode {
                Text(mode.summary(groups: model.settings.hqGroups, voice: model.displayedTransmitVoiceLayout,
                                  singleGroup: model.settings.hfSplitSingleModes.contains(mode.id),
                                  generation: model.settings.modelGeneration))
            }
            Text(L("接收範圍：自動偵測全部模式"))
        }
        .font(Theme.ui(12))
        .foregroundColor(Theme.secondary)
        .lineSpacing(3)
        .fixedSize(horizontal: false, vertical: true)
    }

    // MARK: 同時送語音

    /// 影像疊加只列出目前模式可以使用的版面。跨模式時保留原選擇，避免自動開啟語音。
    private var voiceRow: some View {
        let settings = model.settings
        let layouts = VoiceLayout.allCases.filter { !$0.voiceOnly && $0.supports(panelMode) }
        let layout = settings.voiceEnabled || layouts.contains(settings.voiceLayout) ? settings.voiceLayout : layouts.first ?? .standard
        let idle = model.canSwitchVoice
        return VStack(alignment: .leading, spacing: 6) {
            HStack(spacing: 8) {
                CheckBox(isOn: Binding(get: { settings.voiceEnabled }, set: model.setPictureVoiceEnabled), title: L("影像疊加語音"))
                    .disabled(!idle || layouts.isEmpty)
                    .help(L("發射時將所選語音來源與畫面一起送。接收會自動辨識語音。"))
                Spacer(minLength: 0)
                // 版面是下拉選單：選項排成一列的話，名稱比較長的語言放不下
                Button {
                    showPopupMenu(layouts.map { layout in
                        PopupItem(title: layout.title, selected: layout == settings.voiceLayout) {
                            if model.canSwitchVoice { settings.voiceLayout = layout }
                        }
                    })
                } label: {
                    PopupButtonLabel(title: layout.title).fixedSize(horizontal: true, vertical: false)
                }
                .buttonStyle(.plain)
                .disabled(!idle || !settings.voiceEnabled || layouts.isEmpty)
                .opacity(settings.voiceEnabled ? 1 : 0.45)
                .accessibilityLabel(L("語音模式"))
                .accessibilityValue(layout.title)
                .help(L("模式 8–14 可選短波分頻 V2，語音與畫面分開傳送，畫面放慢 1.8 倍。FM 標準、窄版面分別將畫面放慢 1.5、1.8 倍。"))
            }
            if settings.voiceEnabled {
                if let mode = Modes.find(settings.txModeID), mode.progressive, settings.voiceLayout == .hfSplitV2 {
                    let current = mode.transmitGroups(hqGroups: settings.hqGroups, voice: .hfSplitV2, singleGroup: settings.hfSplitSingleModes.contains(mode.id))
                    HStack(spacing: 8) {
                        Text(L("每張組數")).font(Theme.ui(12))
                        Spacer(minLength: 0)
                        Button {
                            let originals = mode.adjustableGroups ? Array(4...11) : [mode.transmitGroups(hqGroups: settings.hqGroups, voice: nil, singleGroup: false)]
                            showPopupMenu(([1] + originals).map { count in
                                PopupItem(title: splitGroupsTitle(count), selected: current == count) {
                                    if count == 1 {
                                        settings.hfSplitSingleModes.insert(mode.id)
                                    } else {
                                        settings.hfSplitSingleModes.remove(mode.id)
                                        if mode.adjustableGroups { settings.hqGroups = count }
                                    }
                                }
                            })
                        } label: { PopupButtonLabel(title: splitGroupsTitle(current)).fixedSize() }
                        .buttonStyle(.plain)
                        .disabled(!idle)
                        .accessibilityLabel(L("每張組數"))
                        .accessibilityValue(splitGroupsTitle(current))
                        .help(L("選擇發射組數。接收時會自動辨認組數和模型。"))
                    }
                }
                HStack(spacing: 8) {
                    Text(L("語音來源")).font(Theme.ui(12))
                    Spacer(minLength: 0)
                    if model.voiceSourceLockedToMicrophone {
                        PopupButtonLabel(title: VoiceSource.microphone.title, locked: true)
                            .fixedSize()
                            .opacity(0.75)
                            .accessibilityLabel(L("語音來源"))
                            .accessibilityValue(VoiceSource.microphone.title)
                            .help(L("鏡頭模式固定使用麥克風"))
                    } else {
                        Button {
                            showPopupMenu(VoiceSource.allCases.map { source in
                                PopupItem(title: source.title, selected: source == settings.voiceSource) { model.setVoiceSource(source) }
                            })
                        } label: { PopupButtonLabel(title: settings.voiceSource.title).fixedSize() }
                        .buttonStyle(.plain)
                        .disabled(!idle)
                        .accessibilityLabel(L("語音來源"))
                        .accessibilityValue(settings.voiceSource.title)
                    }
                }
            }
            if settings.voiceEnabled || model.voiceRxSynced { voiceStatus }
        }
    }

    private var voiceStatus: some View {
        Text(voiceNote)
            .font(Theme.ui(12))
            .foregroundColor(Theme.secondary)
            .lineSpacing(3)
            .fixedSize(horizontal: false, vertical: true)
            .lineHeight()
    }

    private func splitGroupsTitle(_ groups: Int) -> String {
        groups == 1 ? L("單組（微調）") : L("%d 組（原版）", groups)
    }

    /// 開關下面的那一行：正在和語音一起送、正在收對方的語音，或現在按下發射會怎麼送。
    private var voiceNote: String {
        let settings = model.settings
        if model.voiceTxOn {
            guard let level = model.voiceTxLevelDb else { return L("語音發射中") }
            if model.txVoiceSource == .video {
                return L("語音發射中 · 影片編碼輸入峰值 %.0f dBFS", level)
            }
            return L("語音發射中 · 麥克風 %@", AppModel.dbText(level))
        }
        if model.txPhase == .stopping, model.displayedTransmitVoiceLayout?.voiceOnly == true { return L("語音收尾中") }
        if model.isOnAir { return L("這一次發射沒有語音") }
        if model.voiceRxSynced {
            return model.voiceRxSnrDb.map { L("收到語音 · 訊雜比 %@", AppModel.snrText($0)) } ?? L("收到語音")
        }
        let layout = settings.voiceLayout
        if model.displayedTransmitVoiceLayout?.voiceOnly == true { return L("用麥克風發送語音。即時接收或解碼錄音時，請選擇與發射端相同的版本。") }
        if let problem = model.movieVoiceProblem { return problem }
        guard let mode = Modes.find(settings.txModeID), layout.supports(mode) else {
            if layout == .hfSplitV2 { return L("短波分頻 V2 僅適用於模式 8–14，這次只送畫面") }
            if Modes.find(settings.txModeID)?.receiveFamily == .shortwave { return L("此模式請選短波分頻 V2") }
            return L("FM 請選標準或窄版面")
        }
        let duration = mode.secondsText(groups: settings.hqGroups, voice: layout, singleGroup: settings.hfSplitSingleModes.contains(mode.id))
        if layout == .hfSplitV2 {
            return L("語音 360–1220 Hz，畫面 1335–2611 Hz，每張 %@。", duration)
        }
        return L("和語音一起送時每張 %@（畫面放慢 %@ 倍）", duration, String(format: "%.1f", layout.slowFactor))
    }

    /// 輸出音量：送去電台的聲音大小。放在發射鈕上面，發射中可以一邊看電台的 ALC 一邊調，改了立刻生效。
    private var volumeRow: some View {
        let settings = model.settings
        return HStack(spacing: 8) {
            Text(L("輸出音量")).font(Theme.ui(12)).foregroundColor(Theme.secondary)
            PlainSlider(value: Binding(get: { settings.outputLevelDb }, set: { settings.outputLevelDb = $0 }), range: -40...0, step: 1,
                        tint: Theme.tx)
                .accessibilityLabel(L("輸出音量"))
                .accessibilityValue(AppModel.dbText(settings.outputLevelDb))
            Text(AppModel.dbText(settings.outputLevelDb)).font(Theme.mono(12)).fixedSize().frame(width: 44, alignment: .trailing)
        }
        .frame(height: 20)
        .help(L("送去電台的聲音大小。發射中看著電台的 ALC 調：ALC 剛好不動或只動一點點"))
    }

    private var ready: Bool { model.canTransmit && !model.settings.callsign.isEmpty && !model.decodingRecording }

    @ViewBuilder private var transmitButton: some View {
        if model.txPhase == .idle {
            Button {
                model.toggleTransmit()
            } label: {
                Text(L("開始發射"))
                    .font(Theme.ui(15, .bold))
                    .foregroundColor(Theme.txInk)
                    .frame(maxWidth: .infinity)
                    .frame(height: 44)
                    .background(RoundedRectangle(cornerRadius: 8).fill(Theme.tx))
                    .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .disabled(!ready && model.live)
            .opacity(ready || !model.live ? 1 : 0.45)
            .help(transmitHotkeyHelp(L("開始發射")))
        } else {
            Button {
                model.toggleTransmit()
            } label: {
                Text(model.txPhase == .stopping ? (model.displayedTransmitVoiceLayout?.voiceOnly == true || model.picturePaused ? L("語音收尾中") : L("這張送完就停止…")) : L("停止發射"))
                    .font(Theme.ui(15, .bold))
                    .foregroundColor(Theme.tx)
                    .frame(maxWidth: .infinity)
                    .frame(height: 44)
                    .overlay(RoundedRectangle(cornerRadius: 8).strokeBorder(Theme.tx, lineWidth: 2))
                    .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .help(transmitHotkeyHelp(L("停止發射")))
            // 「結束發射中」也按得下去：再按一次就是立刻停止（見 AppModel.abortTransmit）
        }
    }

    private func transmitHotkeyHelp(_ action: String) -> String {
        guard let hotkey = model.settings.transmitHotkey else { return action }
        return "\(action) (\(hotkey.displayText))"
    }

    private var buttonNote: String {
        if model.switchingPauseVoice {
            return model.txPhase == .stopping ? L("語音收尾中") : L("切換語音中…")
        }
        if model.picturePaused {
            if model.usesStandardPauseVoice && model.txPhase != .stopping { return L("標準 RADE V2 · 重新同步時語音會短暫中斷") }
            return model.txPhase == .stopping ? L("語音收尾中") : L("影像已暫停，語音持續發射")
        }
        if model.picturePausePending, model.txPhase == .transmitting { return pauseNote }
        if model.displayedTransmitVoiceLayout?.voiceOnly == true {
            if model.txPhase == .starting { return L("準備發射") }
            if model.txPhase == .stopping { return L("語音收尾中") }
            if model.txPhase == .transmitting { return L("純語音發射中") }
        }
        if model.txPhase == .stopping { return L("正在送完這張；再按一次立刻停止（這張不完整）") }
        if model.txPhase != .idle, model.scheduledRun { return L("定時發射：影片播完會自動停止，也可以隨時按停止") }
        if model.txPhase == .transmitting, model.videoPlaysOnce { return L("影片播完會自動停止，也可以隨時按停止") }
        if model.txPhase == .transmitting, model.imagesPlayOnce { return L("圖片送完會自動停止，也可以隨時按停止") }
        if model.txPhase != .idle { return L("送完目前這張後放開 PTT，自動回到接收") }
        if model.settings.callsign.isEmpty { return L("還沒設定呼號，請先到設定裡填寫") }
        if model.decodingRecording { return L("正在解碼錄音檔，解完或按停止之後才能發射") }
        if model.live, !model.canTransmit { return L("等來源有畫面後才能發射") }
        if !model.pureVoiceSelected, model.videoPlaysOnce { return L("以 %@ 發射，影片播完自動停止", model.settings.callsign) }
        if !model.pureVoiceSelected, model.imagesPlayOnce { return L("以 %@ 發射，圖片送完自動停止", model.settings.callsign) }
        return L("以 %@ 發射，停止後自動回到接收", model.settings.callsign)
    }
}

// 設定優先縮小預覽以適應視窗。到達最小尺寸後，把完整內容高度交給捲動區。
private struct SidebarSettingsLayout: Layout {
    let viewportHeight: CGFloat

    func sizeThatFits(proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) -> CGSize {
        let minimum = subviews[0].sizeThatFits(ProposedViewSize(width: proposal.width, height: 0))
        return CGSize(width: proposal.width ?? minimum.width, height: max(viewportHeight, minimum.height))
    }

    func placeSubviews(in bounds: CGRect, proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) {
        subviews[0].place(at: bounds.origin, anchor: .topLeading, proposal: ProposedViewSize(bounds.size))
    }
}
