// 設定視窗：呼號、音訊裝置、PTT 控制、顯示的選項。改了立刻生效並存進 UserDefaults。
// （輸出音量在主視窗的發射鈕上面：要一邊發射一邊看著電台調。）
import AppKit
import SwiftUI

struct SettingsView: View {
    @EnvironmentObject var model: AppModel
    @State private var showSetup = false
    @State private var mcpNotice = ""
    @State private var editResumeWork: DispatchWorkItem?
    private enum ReporterField { case callsign, grid, frequency, host, port }
    @FocusState private var reporterField: ReporterField?
    var placeholderControls = false
    /// 整個設定視窗的高度：版面稿是 700，後來多了「顯示」一組，PTT 多了用 CAT 指令的那一種（電台型號、序列速率兩列）。
    /// app 裡有語音的編解碼器時，「音訊」還有語音用的麥克風與喇叭，可捲動檢視。
    static let windowHeight: CGFloat = Voice.available ? 902 : 844
    /// 排版區的高度。真的視窗裡內容會往上延伸到標題列底下，所以要比 windowHeight 少一個標題列的高度。
    var height: CGFloat = SettingsView.windowHeight

    var body: some View {
        VStack(spacing: 0) {
            header
            Rectangle().fill(Theme.barBorder).frame(height: 1)
            ScrollView {
                VStack(alignment: .leading, spacing: 18) {
                    section(L("電台")) { station }
                    if LearnedModel.hasCleanRoomModels {
                        section(L("影像模型")) { modelsSection }
                    }
                    section(L("AI 串接小幫手")) { AISetupGuide(service: model.mcp, settings: model.settings) }
                    section(L("AI 代理（MCP）")) { mcpSection }
                    section(L("Muse 主動通知")) { MuseSettingsView(muse: model.muse) }
                    section(L("快捷鍵")) { hotkeysSection }
                    section(L("音訊")) { audio }
                    section(L("PTT 控制")) { ptt.disabled(model.pttTesting || model.catBusy) }
                    section(L("顯示")) { display }
                }
                .padding(.horizontal, 24)
                .padding(.vertical, 20)
            }
        }
        .frame(width: 560)
        .frame(minHeight: height, maxHeight: .infinity, alignment: .top)
        .font(Theme.ui(13))
        .foregroundColor(Theme.text)
        .background(Theme.background)
        .environment(\.colorScheme, .dark)
        .onAppear {
            model.refreshDevices()
            model.reporterSettingsOpen = true
        }
        .onChange(of: reporterField) { _, focus in
            editResumeWork?.cancel()
            editResumeWork = nil
            model.reporterFrequencyFocused = focus == .frequency
            model.reporterEditing = false
        }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didResignKeyNotification)) { note in
            if let window = note.object as? NSWindow, window.title == AppIdentity.settingsTitle {
                endReporterEditing()
            } else if NSApp.keyWindow?.title != AppIdentity.settingsTitle {
                endReporterEditing()
            }
        }
        .onDisappear {
            editResumeWork?.cancel()
            editResumeWork = nil
            model.reporterSettingsOpen = false
            model.reporterFrequencyFocused = false
            model.reporterEditing = false
            model.cancelPTTTest()
        }
        .sheet(isPresented: $showSetup, onDismiss: { model.setupWizardOpen = false }) {
            SetupWizard(settings: model.settings, invitation: false)
        }
    }

    /// 頂列的高度
    static let headerHeight: CGFloat = 44

    private var header: some View {
        // 左邊是視窗的控制鈕（真的視窗由 TitlebarButtonLayout 排到這裡；算示範圖時畫三個灰點），右邊留一樣寬，標題才會在正中央
        let side = placeholderControls ? 52 : max(52, TitlebarMetrics.buttonsWidth)
        return HStack(spacing: 12) {
            HStack(spacing: 8) {
                ForEach(0..<3, id: \.self) { _ in
                    Circle().fill(placeholderControls ? Theme.trafficLight : Color.clear).frame(width: 12, height: 12)
                }
            }
            .frame(width: side, alignment: .leading)
            .accessibilityHidden(true)
            Text(AppIdentity.settingsTitle).font(Theme.ui(13, .semibold)).frame(maxWidth: .infinity)
            Color.clear.frame(width: side, height: 1)
        }
        .padding(.horizontal, 16)
        .frame(height: SettingsView.headerHeight)
        .background(Theme.bar)
    }

    private func section<Content: View>(_ title: String, @ViewBuilder content: () -> Content) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            SectionTitle(title)
            VStack(spacing: 0) { content() }
                .background(RoundedRectangle(cornerRadius: 8).fill(Theme.panel))
        }
    }

    /// 卡片裡的一列：左邊是名稱與說明，右邊是控制元件。
    private func row<Control: View>(_ label: String, _ detail: String? = nil, first: Bool = false, minHeight: CGFloat? = nil,
                                    @ViewBuilder control: () -> Control) -> some View {
        HStack(spacing: 16) {
            VStack(alignment: .leading, spacing: 0) {
                Text(label).frame(height: 18)
                if let detail { Text(detail).font(Theme.ui(12)).foregroundColor(Theme.secondary).frame(height: 18) }
            }
            Spacer(minLength: 0)
            // 控制元件一律用自己的大小；不這樣做的話，HStack 分配寬度時會把裡面的文字擠成 0
            control().fixedSize()
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 10)
        .padding(.top, first || minHeight != nil ? 0 : 1)
        .frame(minHeight: minHeight)
        .overlay(alignment: .top) { if !first { Rectangle().fill(Theme.separator).frame(height: 1) } }
    }

    private func field(_ text: Binding<String>, width: CGFloat, font: Font, tracking: CGFloat = 0, label: String) -> some View {
        TextField("", text: text)
            .textFieldStyle(.plain)
            .font(font)
            .tracking(tracking)
            .foregroundColor(Theme.text)
            .padding(.horizontal, 10)
            .frame(width: width, height: 28)
            .background(RoundedRectangle(cornerRadius: 6).fill(Theme.well))
            .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(Theme.buttonRing, lineWidth: 1))
            .accessibilityLabel(label)
    }

    private func markReporterFieldEdited() {
        editResumeWork?.cancel()
        model.reporterEditing = true
        let work = DispatchWorkItem {
            editResumeWork = nil
            model.reporterEditing = false
        }
        editResumeWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.8, execute: work)
    }

    private func endReporterEditing() {
        editResumeWork?.cancel()
        editResumeWork = nil
        reporterField = nil
        model.reporterFrequencyFocused = false
        model.reporterEditing = false
    }

    // MARK: 電台

    @ViewBuilder private var station: some View {
        let settings = model.settings
        row(L("我的呼號"), L("寫進每張畫面的標頭，最多 9 個字元"), first: true) {
            field(Binding(get: { settings.callsign }, set: {
                let next = NBTV.normalizeCallsign($0)
                guard next != settings.callsign else { return }
                markReporterFieldEdited()
                settings.callsign = next
            }),
                  width: 150, font: Theme.mono(13, .semibold), tracking: 0.52, label: L("我的呼號"))
                .focused($reporterField, equals: .callsign)
                .onSubmit { endReporterEditing() }
        }
        if Voice.available { reporterSettings }
        row(L("設定精靈")) {
            Button(L("開始設定")) {
                endReporterEditing()
                model.setupWizardOpen = true
                showSetup = true
            }
            .buttonStyle(SmallButtonStyle(enabled: model.canOpenSetup))
            .disabled(!model.canOpenSetup)
        }
    }

    @ViewBuilder private var reporterSettings: some View {
        let settings = model.settings
        VStack(alignment: .leading, spacing: 6) {
            CheckBox(isOn: Binding(get: { settings.reporterEnabled }, set: {
                endReporterEditing()
                settings.reporterEnabled = $0
            }), title: L("啟用 FreeDV Reporter"))
            Text(L("開啟語音時，在 qso.freedv.org 公開呼號、網格、頻率、收發狀態、收訊報告與自訂訊息。"))
                .font(Theme.ui(12)).foregroundColor(Theme.secondary).fixedSize(horizontal: false, vertical: true)
            HStack {
                CheckBox(isOn: Binding(get: { settings.hamDVEnabled }, set: {
                    endReporterEditing()
                    settings.hamDVEnabled = $0
                }), title: L("啟用 HamDV 地圖通報"))
                Spacer(minLength: 4)
                Link(L("開啟 HamDV 地圖"), destination: URL(string: "https://hamdv.rfcake.com/")!)
                    .font(Theme.ui(12)).foregroundColor(Theme.rx)
            }
            .padding(.top, 6)
            Text(L("使用 RADE V1／V2、NORA V1／V2 或 Mondrian 純語音時，hamdv.rfcake.com 會公開本台呼號、網格、頻率、模式、收發狀態、訊雜比及解出的對方呼號，供回放約 24 小時。連線時也會傳送作業系統與 NBeeTV 版本。不傳語音或圖片。"))
                .font(Theme.ui(12)).foregroundColor(Theme.secondary).fixedSize(horizontal: false, vertical: true)
            Text(L("兩項通報可分別啟用，共用本台呼號、網格與頻率。"))
                .font(Theme.ui(12)).foregroundColor(Theme.secondary).fixedSize(horizontal: false, vertical: true)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(.horizontal, 14)
        .padding(.vertical, 10)
        .overlay(alignment: .top) { Rectangle().fill(Theme.separator).frame(height: 1) }
        if settings.reporterEnabled || settings.hamDVEnabled {
            row(L("網格（4 或 6 碼）")) {
                field(Binding(get: { settings.reporterGrid }, set: {
                    let next = $0.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
                    guard next != settings.reporterGrid else { return }
                    markReporterFieldEdited()
                    settings.reporterGrid = next
                }), width: 150, font: Theme.mono(13), label: L("網格（4 或 6 碼）"))
                    .focused($reporterField, equals: .grid)
                    .onSubmit { reporterField = .frequency }
            }
            row(L("通報頻率（kHz）")) {
                HStack(spacing: 8) {
                    if model.reporterUsingCAT { Text("CAT").font(Theme.ui(12, .semibold)).foregroundColor(Theme.rx) }
                    field(Binding(get: { model.reporterFrequency }, set: {
                        let next = $0.trimmingCharacters(in: .whitespacesAndNewlines)
                        guard next != model.reporterFrequency else { return }
                        markReporterFieldEdited()
                        model.reporterFrequency = next
                    }), width: 150, font: Theme.mono(13), label: L("通報頻率（kHz）"))
                        .focused($reporterField, equals: .frequency)
                        .onSubmit { endReporterEditing() }
                }
            }
            VStack(alignment: .leading, spacing: 4) {
                if settings.reporterEnabled { Text("FreeDV · " + model.reporterMessage) }
                if settings.hamDVEnabled { Text(model.hamDVMessage) }
            }
            .font(Theme.ui(12)).foregroundColor(Theme.secondary)
            .fixedSize(horizontal: false, vertical: true)
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 14).padding(.bottom, 10)
        }
    }

    @ViewBuilder private var mcpSection: some View {
        let settings = model.settings
        let service = model.mcp
        VStack(alignment: .leading, spacing: 6) {
            CheckBox(isOn: Binding(get: { settings.mcpEnabled }, set: {
                mcpNotice = ""
                settings.mcpEnabled = $0
            }), title: L("啟用本機唯讀 MCP"))
            Text(L("同一台電腦上使用相同帳號的程式可讀取即時接收資訊。AI 代理可能將獲准讀取的資料傳送到雲端。"))
                .font(Theme.ui(12)).foregroundColor(Theme.secondary).fixedSize(horizontal: false, vertical: true)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(.horizontal, 14).padding(.vertical, 10)
        if settings.mcpEnabled {
            VStack(alignment: .leading, spacing: 10) {
                if service.running {
                    TimelineView(.periodic(from: .now, by: 1)) { _ in
                        let clients = service.clients, subscriptions = service.subscribers
                        HStack(spacing: 7) {
                            Circle().fill(clients > 0 ? Theme.rx : Theme.secondary).frame(width: 7, height: 7)
                            Text("stdio · " + (clients > 0 ? L("連線 %d，訂閱 %d", clients, subscriptions) : L("等待代理連線")))
                                .font(Theme.ui(12, .semibold))
                        }
                    }
                } else {
                    Text(L("無法啟用 MCP。請確認沒有其他實例正在使用，再重新啟用。"))
                        .font(Theme.ui(12)).foregroundColor(Theme.tx).fixedSize(horizontal: false, vertical: true)
                }
                CheckBox(isOn: Binding(get: { settings.mcpNotify }, set: { settings.mcpNotify = $0 }),
                         title: L("收到新圖時通知代理") + " (stdio)")
                CheckBox(isOn: Binding(get: { settings.mcpImages }, set: { settings.mcpImages = $0 }),
                         title: L("允許讀取圖片"))
                CheckBox(isOn: Binding(get: { settings.mcpCallsigns }, set: { settings.mcpCallsigns = $0 }),
                         title: L("允許讀取呼號"))
                Text(L("本機 MCP 與一般 HTTP 只提供最近 10 分鐘的收圖。"))
                    .font(Theme.ui(12)).foregroundColor(Theme.secondary).fixedSize(horizontal: false, vertical: true)
                HStack(spacing: 10) {
                    Button(L("複製 MCP 設定")) {
                        let config = ReceiveMCP.configuration
                        guard !config.isEmpty else { return }
                        NSPasteboard.general.clearContents()
                        if NSPasteboard.general.setString(config, forType: .string) {
                            mcpNotice = L("已複製 MCP 設定")
                        }
                    }
                    .buttonStyle(SmallButtonStyle())
                    Button(settings.mcpNotify ? L("送出測試通知") : L("建立 TEST 測試圖")) {
                        service.sendTest()
                        mcpNotice = L("已建立測試圖，未發射訊號。")
                    }
                    .buttonStyle(SmallButtonStyle(enabled: service.running)).disabled(!service.running)
                }
                Text(mcpNotice.isEmpty ? L("將複製的設定貼到支援 stdio 的代理，並保持 NBeeTV 開啟。") : mcpNotice)
                    .font(Theme.ui(12)).foregroundColor(mcpNotice.isEmpty ? Theme.secondary : Theme.rx)
                    .fixedSize(horizontal: false, vertical: true)
                    .task(id: mcpNotice) {
                        guard !mcpNotice.isEmpty else { return }
                        try? await Task.sleep(for: .seconds(4))
                        if !Task.isCancelled { mcpNotice = "" }
                    }
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 14).padding(.vertical, 12)
            .overlay(alignment: .top) { Rectangle().fill(Theme.separator).frame(height: 1) }
            if service.running {
                MCPClaudeSettings(service: service, settings: settings)
                MCPHTTPSettings(service: service)
            }
        }
    }

    // MARK: 影像模型（新舊模型過渡期）

    @ViewBuilder private var modelsSection: some View {
        let settings = model.settings
        row(L("發射模型版本"), L("接收端已同時支援新舊兩版模型"), first: true) {
            SegmentedControl(options: ModelGeneration.allCases.map { ($0, $0.title) },
                             selection: Binding(get: { settings.modelGeneration }, set: {
                                 endReporterEditing()
                                 model.setModelGeneration($0)
                             }),
                             horizontalPadding: 12, fillWidth: false)
                .disabled(model.txPhase != .idle)
                .accessibilityLabel(L("發射模型版本"))
        }
        Text(settings.modelGeneration == .legacy
             ? L("目前使用舊版模型（與現有版本相容）。舊版模型未來將會被新版模型取代並移除。")
             : L("目前使用新版無版權模型，畫質與弱訊號表現更佳；對手端須升級至支援新版模型的 NBeeTV。"))
            .font(Theme.ui(12))
            .foregroundColor(settings.modelGeneration == .legacy ? Theme.tx : Theme.secondary)
            .fixedSize(horizontal: false, vertical: true)
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 14)
            .padding(.bottom, 10)
    }

    // MARK: 快捷鍵

    @ViewBuilder private var hotkeysSection: some View {
        let settings = model.settings
        row(L("開始／停止發射"), L("點擊按鈕後按下組合鍵或功能鍵（F1–F12），按 Esc 取消"), first: true) {
            HotkeyRecorderButton(
                shortcut: Binding(get: { settings.transmitHotkey }, set: { settings.transmitHotkey = $0 }),
                defaultShortcut: .defaultTransmit
            )
        }
    }

    // MARK: 顯示

    private var display: some View {
        let settings = model.settings
        return row(L("在收到的畫面上標示訊雜比"), L("畫面與縮圖的左上角，標出每張的訊雜比與接收模型名稱"), first: true) {
            CheckBox(isOn: Binding(get: { settings.showFrameSNR }, set: { settings.showFrameSNR = $0 }), title: "")
                .accessibilityLabel(L("在收到的畫面上標示訊雜比"))
        }
    }

    // MARK: 音訊

    @ViewBuilder private var audio: some View {
        let settings = model.settings
        row(L("輸入裝置"), L("從電台收進來的聲音"), first: true) {
            devicePicker(devices: model.inputDevices, uid: settings.inputDeviceUID, current: model.inputDeviceName) { settings.inputDeviceUID = $0 }
        }
        row(L("輸出裝置"), L("送去電台發射的聲音")) {
            devicePicker(devices: model.outputDevices, uid: settings.outputDeviceUID, current: model.outputDeviceName) { settings.outputDeviceUID = $0 }
        }
        if Voice.available {
            row(L("麥克風"), L("用來傳送你說的話")) {
                devicePicker(devices: model.inputDevices, uid: settings.microphoneUID, current: model.microphoneName) { settings.microphoneUID = $0 }
                    .accessibilityLabel(L("語音用的麥克風：%@", model.microphoneName))
            }
            row(L("喇叭"), L("用來聆聽收到的語音")) {
                devicePicker(devices: model.outputDevices, uid: settings.speakerUID, current: model.speakerName) { settings.speakerUID = $0 }
                    .accessibilityLabel(L("語音用的喇叭：%@", model.speakerName))
            }
            if model.txPhase == .idle, !model.decodingRecording, let warning = model.speakerWarning {
                Label(warning, systemImage: "speaker.slash.fill")
                    .font(Theme.ui(12)).foregroundColor(Theme.tx)
                    .fixedSize(horizontal: false, vertical: true)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(.horizontal, 14)
            }
        }
        Text(L("每一項可分別選擇裝置，或選「系統預設」使用電腦的設定。"))
            .font(Theme.ui(12)).foregroundColor(Theme.secondary)
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 14).padding(.vertical, 8)
        if Voice.available {
            VStack(alignment: .leading, spacing: 4) {
                CheckBox(isOn: Binding(get: { settings.standardV2OnPause }, set: { settings.standardV2OnPause = $0 }),
                         title: L("暫停影像時切換標準 RADE V2"))
                    .disabled(model.txPhase != .idle || settings.voiceLayout.splitNora)
                Text(settings.voiceLayout.splitNora
                     ? L("此設定只適用於短波分頻 RADE V2。NORA V2 暫停影像時維持原分頻。")
                     : L("短波分頻 V2 使用麥克風時，暫停影像可讓其他 RADE V2 軟體接收。切換需重新同步。關閉可維持分頻語音。"))
                    .font(Theme.ui(12)).foregroundColor(Theme.secondary).fixedSize(horizontal: false, vertical: true)
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.horizontal, 14).padding(.vertical, 10)
            .overlay(alignment: .top) { Rectangle().fill(Theme.separator).frame(height: 1) }
        }
    }

    private func devicePicker(devices: [AudioDevice], uid: String, current: String, width: CGFloat = 220,
                              select: @escaping (String) -> Void) -> some View {
        Button {
            model.refreshDevices()
            var items = [PopupItem(title: L("系統預設"), selected: uid.isEmpty) { select("") }]
            items += devices.map { device in PopupItem(title: device.name, selected: device.uid == uid) { select(device.uid) } }
            showPopupMenu(items)
        } label: {
            PopupButtonLabel(title: current).frame(width: width)
        }
        .buttonStyle(.plain)
    }

    // MARK: PTT

    @ViewBuilder private var ptt: some View {
        let settings = model.settings
        VStack(spacing: 0) {
            RadioRow(title: L("不控制，使用電台的 VOX"), selected: settings.pttMode == .none) { settings.pttMode = .none }
            RadioRow(title: L("序列埠的 RTS 或 DTR"), selected: settings.pttMode == .serial) { settings.pttMode = .serial }
            RadioRow(title: L("電台的 CAT 指令（經序列埠，由 Hamlib 翻譯）"), selected: settings.pttMode == .cat) { settings.pttMode = .cat }
            RadioRow(title: L("Hamlib rigctld（TCP）"), selected: settings.pttMode == .rigctld) { settings.pttMode = .rigctld }
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 6)

        row(L("序列埠"), L("RTS／DTR、CAT 共用"), minHeight: 48) {
            HStack(spacing: 8) {
                Button {
                    model.refreshDevices()
                    showPopupMenu(model.serialPorts.map { port in
                        PopupItem(title: port, selected: port == settings.serialPort) { settings.serialPort = port }
                    }, emptyTitle: L("（沒有序列埠）"))
                } label: {
                    PopupButtonLabel(title: settings.serialPort.isEmpty ? L("尚未選擇") : settings.serialPort, monospaced: !settings.serialPort.isEmpty)
                        .frame(width: 200)
                }
                .buttonStyle(.plain)
                .accessibilityLabel(L("序列埠"))
                SegmentedControl(options: [(SerialLine.rts, "RTS"), (SerialLine.dtr, "DTR")],
                                 selection: Binding(get: { settings.serialLine }, set: { settings.serialLine = $0 }),
                                 horizontalPadding: 12, fillWidth: false)
            }
        }
        row(L("電台型號"), rigModelDetail) {
            Button {
                showPopupMenu(SettingsView.rigModelItems(selected: settings.rigModel) { rig in
                    settings.rigModel = rig.id
                    settings.rigModelName = rig.title
                }, emptyTitle: L("（這台電腦沒有裝 Hamlib）"))
            } label: {
                PopupButtonLabel(title: settings.rigModel > 0 ? settings.rigModelTitle : L("尚未選擇")).frame(width: 220)
            }
            .buttonStyle(.plain)
            .accessibilityLabel(L("電台型號：%@", settings.rigModel > 0 ? settings.rigModelTitle : L("尚未選擇")))
        }
        row(L("序列速率"), L("要和電台裡設定的 CAT 速率相同")) {
            Button {
                var items = [PopupItem(title: L("依型號的預設"), selected: settings.serialBaud == 0) { settings.serialBaud = 0 }]
                items += Hamlib.baudRates.map { rate in
                    PopupItem(title: "\(rate) bps", selected: settings.serialBaud == rate) { settings.serialBaud = rate }
                }
                showPopupMenu(items)
            } label: {
                PopupButtonLabel(title: settings.serialBaud == 0 ? L("依型號的預設") : "\(settings.serialBaud) bps").frame(width: 220)
            }
            .buttonStyle(.plain)
            .accessibilityLabel(L("序列速率：%@", settings.serialBaud == 0 ? L("依型號的預設") : "\(settings.serialBaud) bps"))
        }
        row(L("rigctld 位址"), L("TCP 連線，本機或遠端都可以")) {
            HStack(spacing: 6) {
                field(Binding(get: { settings.rigHost }, set: {
                    let next = $0.trimmingCharacters(in: .whitespaces)
                    guard next != settings.rigHost else { return }
                    markReporterFieldEdited()
                    settings.rigHost = next
                }),
                      width: 150, font: Theme.mono(12), label: L("rigctld 位址"))
                    .focused($reporterField, equals: .host)
                    .onSubmit { endReporterEditing() }
                Text(verbatim: ":").foregroundColor(Theme.secondary).accessibilityHidden(true)
                field(Binding(get: { settings.rigPort }, set: {
                    let next = $0.filter(\.isNumber)
                    guard next != settings.rigPort else { return }
                    markReporterFieldEdited()
                    settings.rigPort = next
                }),
                      width: 64, font: Theme.mono(12), label: L("rigctld 連接埠"))
                    .focused($reporterField, equals: .port)
                    .onSubmit { endReporterEditing() }
            }
        }
        if settings.pttMode.usesCAT {
            HStack(spacing: 12) {
                Text(!model.pttTesting && (model.txPhase != .idle || model.scheduleArmed)
                     ? L("請先停止發射並關閉定時發射") : model.pttTestStatus ?? L("按下 PTT 半秒後自動放開"))
                    .font(Theme.ui(12)).foregroundColor(Theme.secondary)
                    .fixedSize(horizontal: false, vertical: true)
                Spacer()
                Button(L("測試 CAT PTT")) { model.testPTT() }
                    .buttonStyle(SmallButtonStyle(enabled: model.canTestPTT))
                    .disabled(!model.canTestPTT)
            }
            .padding(.horizontal, 14).padding(.vertical, 10)
            .overlay(alignment: .top) { Rectangle().fill(Theme.separator).frame(height: 1) }
        }
    }

    /// 「電台型號」那一列的說明。選了 CAT 卻沒有裝 Hamlib 的時候直接寫出來，不要等到發射才知道。
    private var rigModelDetail: String {
        if model.settings.pttMode == .cat, !Hamlib.isInstalled { return L("找不到 Hamlib，請先安裝") }
        return L("用 CAT 指令時要選")
    }

    /// 電台型號的選單：依廠牌分組，每個廠牌一個子選單（Hamlib 支援三百多個型號，排成一長串找不到）。
    /// selected 是目前選的型號（它和它的廠牌前面打勾）；選了哪一個由 select 回報。沒有裝 Hamlib 時是空的。
    static func rigModelItems(selected: Int, select: @escaping (Hamlib.Model) -> Void) -> [PopupItem] {
        Hamlib.modelsByManufacturer().map { group in
            PopupItem(title: group.manufacturer.isEmpty ? L("其他") : group.manufacturer,
                      selected: group.models.contains { $0.id == selected },
                      children: group.models.map { rig in
                          PopupItem(title: rig.name, selected: rig.id == selected) { select(rig) }
                      })
        }
    }
}

private struct MCPHTTPSettings: View {
    @ObservedObject var service: ReceiveMCP
    @State private var port = String(ReceiveMCP.defaultHTTPPort)
    @State private var notice = ""
    @State private var error = ""

    private func enable(_ enabled: Bool) {
        notice = ""
        error = ""
        if !enabled {
            port = String(service.httpPort)
            service.stopHTTP()
            return
        }
        guard let number = Int(port), ReceiveMCP.httpPortRange.contains(number) else {
            error = L("請輸入 1024 到 65535 的連接埠。")
            return
        }
        if !service.startHTTP(port: number) { error = L("無法啟用 HTTP，請改用其他連接埠再試。") }
    }

    private func report(_ success: Bool, _ message: String, failure: String = L("無法複製到剪貼簿。")) {
        notice = success ? message : ""
        error = success ? "" : failure
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack(spacing: 8) {
                CheckBox(isOn: Binding(get: { service.httpPort != 0 }, set: enable),
                         title: L("啟用 Streamable HTTP（僅限本次執行）"))
                Spacer(minLength: 0)
                if service.httpPort == 0 {
                    Text(L("連接埠")).font(Theme.ui(12)).foregroundColor(Theme.secondary)
                    TextField("", text: $port)
                        .font(Theme.mono(12)).frame(width: 64)
                        .accessibilityLabel(L("連接埠"))
                        .onChange(of: port) { _, _ in error = "" }
                }
            }
            if let url = service.httpURL {
                HStack(spacing: 8) {
                    Circle().fill(Theme.rx).frame(width: 7, height: 7)
                    Text(verbatim: url).font(Theme.mono(12)).textSelection(.enabled)
                    Spacer(minLength: 0)
                    Button(L("複製網址")) {
                        NSPasteboard.general.clearContents()
                        report(NSPasteboard.general.setString(url, forType: .string), L("已複製本機網址"))
                    }
                    .buttonStyle(SmallButtonStyle())
                }
                HStack(spacing: 10) {
                    Button(L("複製 Bearer Token")) {
                        report(service.copyHTTPToken(), L("已複製權杖，60 秒後自動從剪貼簿清除。"))
                    }
                    Button(L("更換權杖")) {
                        report(service.rotateHTTPToken(), L("已更換權杖，請更新代理設定。"), failure: L("無法更換權杖，HTTP 已關閉。"))
                    }
                }
                .buttonStyle(SmallButtonStyle())
            }
            if !error.isEmpty {
                Text(error).font(Theme.ui(12)).foregroundColor(Theme.tx).fixedSize(horizontal: false, vertical: true)
            } else if !notice.isEmpty {
                Text(notice).font(Theme.ui(12)).foregroundColor(Theme.rx).fixedSize(horizontal: false, vertical: true)
                    .task(id: notice) {
                        try? await Task.sleep(for: .seconds(5))
                        if !Task.isCancelled { notice = "" }
                    }
            }
            Text(L("僅限本機。關閉 HTTP 即撤銷權杖。") + " " + L("HTTP 由代理主動查詢收圖。"))
                .font(Theme.ui(12)).foregroundColor(Theme.secondary).fixedSize(horizontal: false, vertical: true)
            Text(L("Muse 主動通知不需要 HTTP。若要讓其他裝置上的代理查圖，可用 Tailscale Serve 轉送，在代理中填入以 /mcp 結尾的 HTTPS 網址和 Bearer Token。"))
                .font(Theme.ui(12)).foregroundColor(Theme.secondary).fixedSize(horizontal: false, vertical: true)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(.horizontal, 14).padding(.vertical, 12)
        .overlay(alignment: .top) { Rectangle().fill(Theme.separator).frame(height: 1) }
    }
}

private struct MCPClaudeSettings: View {
    @ObservedObject var service: ReceiveMCP
    @ObservedObject var settings: AppSettings
    @State private var port = String(ReceiveMCP.defaultClaudePort)
    @State private var origin = ""
    @State private var confirmTunnel = false
    @State private var confirmRevoke = false
    @State private var notice = ""
    @State private var useProxy = false

    private func detail(_ text: String, color: Color = Theme.secondary) -> some View {
        Text(text).font(Theme.ui(12)).foregroundColor(color).fixedSize(horizontal: false, vertical: true)
    }

    private func enable(_ on: Bool) {
        notice = ""
        origin = ""
        if on {
            service.startClaude(port: Int(port) ?? 0)
        } else {
            port = String(service.claudePort)
            service.stopClaude()
        }
    }

    private func cacheTitle(_ minutes: Int) -> String {
        minutes < 60 ? L("%d 分鐘", minutes) : L("%d 小時", minutes / 60)
    }

    private var cachePicker: some View {
        let title = cacheTitle(settings.mcpClaudeCacheMinutes)
        return HStack(spacing: 10) {
            Text(L("Claude 收圖範圍")).font(Theme.ui(13))
            Spacer(minLength: 0)
            Button {
                showPopupMenu(AppSettings.claudeCacheMinuteOptions.map { minutes in
                    PopupItem(title: cacheTitle(minutes), selected: minutes == settings.mcpClaudeCacheMinutes) {
                        settings.mcpClaudeCacheMinutes = minutes
                    }
                })
            } label: {
                PopupButtonLabel(title: title).frame(width: 138)
            }
            .buttonStyle(.plain)
            .accessibilityLabel(L("Claude 收圖範圍"))
            .accessibilityValue(title)
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 9) {
            HStack(spacing: 8) {
                CheckBox(isOn: Binding(get: { service.claudePort != 0 }, set: enable),
                         title: L("Claude 網頁連接器"))
                Spacer(minLength: 0)
                if service.claudePort == 0 {
                    Text(L("連接埠")).font(Theme.ui(12)).foregroundColor(Theme.secondary)
                    TextField("", text: $port).font(Theme.mono(12)).frame(width: 64)
                        .accessibilityLabel(L("連接埠"))
                }
            }
            detail(L("Claude 和 Duet 可單次等待新圖最多 60 秒。連接器無法喚醒 Duet。獲准資料會經代理伺服器傳給 Claude。"))
            cachePicker
            detail(L("Claude 和 Duet 最多可讀取最近 1,024 張收圖。僅在連接器開啟時延長保留時間，縮短範圍立即生效。圖片與呼號沿用 MCP 權限。"))
            HStack(spacing: 10) {
                Text(L("授權期限")).font(Theme.ui(13))
                Spacer(minLength: 0)
                SegmentedControl(options: AppSettings.claudeDayOptions.map { ($0, L("%d 天", $0)) },
                                 selection: $settings.mcpClaudeDays, horizontalPadding: 8, fillWidth: false)
                    .accessibilityLabel(L("授權期限"))
            }
            detail(L("適用於新授權。若要立即變更，請撤銷現有授權，再從 Claude 重新連接。"))
            if let url = service.claudeURL {
                connection(url)
            } else if service.claudeOpeningTunnel {
                HStack(spacing: 8) {
                    ProgressView().controlSize(.small)
                    detail(L("正在建立臨時 HTTPS 網址…"))
                    Spacer(minLength: 0)
                    Button(L("取消")) { enable(false) }.buttonStyle(SmallButtonStyle())
                }
            } else if service.claudePort != 0 {
                setup
            }
            if service.claudeURL == nil && !service.claudeError.isEmpty { detail(service.claudeError, color: Theme.tx) }
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(.horizontal, 14).padding(.vertical, 12)
        .overlay(alignment: .top) { Rectangle().fill(Theme.separator).frame(height: 1) }
        .alert(L("透過 Cloudflare 建立公開網址？"), isPresented: $confirmTunnel) {
            Button(L("取消"), role: .cancel) {}
            Button(L("建立臨時 HTTPS 網址")) { service.startClaudeTunnel() }
        } message: {
            Text(L("NBeeTV 將啟動這台 Mac 上的 cloudflared，讓網際網路可連到 Claude 專用入口。讀取資料須先授權，連線內容會經過 Cloudflare。關閉連接器或結束 NBeeTV 後，網址與授權都會失效。"))
        }
        .alert(L("撤銷 Claude 現有的授權？"), isPresented: $confirmRevoke) {
            Button(L("取消"), role: .cancel) {}
            Button(L("撤銷並產生新碼"), role: .destructive) { service.renewClaude() }
        } message: {
            Text(L("舊的授權碼和連線將失效，請回到 Claude 重新連接。"))
        }
    }

    @ViewBuilder private var setup: some View {
        if service.hasCloudflared {
            DisclosureGroup(L("固定 HTTPS 網址與具名通道"), isExpanded: $useProxy) {
                proxy.padding(.top, 6)
            }
            HStack(spacing: 10) {
                Button(L("建立臨時 HTTPS 網址")) { confirmTunnel = true }.buttonStyle(SmallButtonStyle())
                detail("Cloudflare Quick Tunnel")
            }
        } else {
            detail(L("若要自動建立臨時 HTTPS 網址，請先安裝 cloudflared。也可以設定自己的反向代理。"))
            proxy
        }
    }

    private var proxy: some View {
        VStack(alignment: .leading, spacing: 8) {
            detail(L("使用 Cloudflare 具名通道時，請在控制台新增專用主機名稱，目標選擇 HTTP，並填入下方位址。"))
            HStack {
                Button(L("複製本機位址")) {
                    NSPasteboard.general.clearContents()
                    notice = NSPasteboard.general.setString("127.0.0.1:\(service.claudePort)", forType: .string)
                        ? L("已複製本機位址") : L("無法複製到剪貼簿。")
                }.buttonStyle(SmallButtonStyle())
                if !notice.isEmpty { detail(notice) }
            }
            detail(L("將專用公開網域的所有路徑轉送至 %@，保留原始 Host 標頭。", "http://127.0.0.1:\(service.claudePort)"))
            HStack(spacing: 8) {
                TextField("https://mcp.example.com", text: $origin)
                    .accessibilityLabel(L("使用自己的 HTTPS 網址"))
                    .font(Theme.mono(12))
                Button(L("開啟 Claude 授權")) {
                    notice = ""
                    service.publishClaude(origin: origin)
                    if service.claudeURL != nil { origin = "" }
                }
                .buttonStyle(SmallButtonStyle(enabled: !origin.isEmpty)).disabled(origin.isEmpty)
            }
        }
    }

    @ViewBuilder private func diagnostic(_ value: Int) -> some View {
        let paths = ["", "/mcp", "/.well-known", "/register", "/authorize", "/token"]
        let phase = value / 1000
        if phase > 0 && phase < paths.count {
            detail(L("最近一次請求為 %@，回應 HTTP %d。", paths[phase], value % 1000))
            if value == 1401 {
                detail(L("已收到連線請求，正在等待授權。"))
            } else if value == 3201 || value == 4200 {
                detail(L("已收到註冊請求，請在瀏覽器完成授權。"))
            }
        } else if service.claudeCheck != .checking {
            detail(L("尚未收到其他連線請求。"))
        }
    }

    @ViewBuilder private func connection(_ url: String) -> some View {
        if service.fixedRoute != nil {
            CheckBox(isOn: Binding(get: { service.rememberClaude }, set: service.setRememberClaude),
                     title: L("下次啟動時自動開啟固定網址"))
            detail(L("僅限固定網域。正常結束 App 時，將尚未到期的授權存入這台 Mac 的鑰匙圈。停用連接器或 MCP 即清除。"))
        }
        switch service.claudeCheck {
        case .checking:
            HStack {
                ProgressView().controlSize(.small)
                detail(L("正在確認 HTTPS 網址與 OAuth 設定…"))
            }
        case .ready:
            detail(L("這台 Mac 已確認 HTTPS 網址可用。若已新增 NBeeTV，請直接按「連接」。"), color: Theme.rx)
        case .failed(let reason):
            detail(L("無法連上公開網址（%@）。請稍後再檢查，無須重建通道。", reason), color: Theme.tx)
        case .untested:
            EmptyView()
        }
        let canCopy = service.claudeCheck == .ready || service.claudeCheck == .untested
        if canCopy {
            detail(L("在 Claude 新增自訂連接器，網址填下方完整網址，名稱填 NBeeTV。"))
            Text(verbatim: url).font(Theme.mono(12)).textSelection(.enabled)
                .fixedSize(horizontal: false, vertical: true)
        }
        HStack(spacing: 8) {
            if canCopy {
                Button(L("複製 Claude 網址")) {
                    NSPasteboard.general.clearContents()
                    notice = NSPasteboard.general.setString(url, forType: .string) ? L("已複製 Claude 網址") : L("無法複製到剪貼簿。")
                }
                .buttonStyle(SmallButtonStyle())
            }
            if service.claudeCheck != .checking {
                Button(L("檢查連線")) { notice = ""; service.checkClaude() }
                    .buttonStyle(SmallButtonStyle())
            }
            if !notice.isEmpty {
                detail(notice).task(id: notice) {
                    try? await Task.sleep(for: .seconds(4))
                    if !Task.isCancelled { notice = "" }
                }
            }
        }
        // 只在畫面顯示時查詢本機授權狀態，不向 Claude 或代理伺服器發出請求。
        TimelineView(.periodic(from: .now, by: 1)) { _ in
            VStack(alignment: .leading, spacing: 7) {
                if service.claudeConnected {
                    Label(service.claudeRestored ? L("已恢復固定網址與授權。") : L("Claude 已取得授權"),
                          systemImage: "checkmark.circle.fill").foregroundColor(Theme.rx)
                    if let expiration = service.claudeExpiration {
                        detail(L("目前授權到期時間為 %@。", expiration.formatted(date: .abbreviated, time: .shortened)))
                    }
                    if service.claudeWaiting {
                        detail(L("連接器正在等下一張圖，可按上方測試按鈕。"), color: Theme.rx)
                    } else {
                        detail(L("測試只需確認 TEST 事件，不必開放圖片或呼號。若先收到真實圖片，Claude 仍會收到這次接收的資訊。"))
                        Button(L("複製 Duet 測試指令")) {
                            let prompt = L("請只呼叫一次 NBeeTV 的 wait_for_next_image，最多等 60 秒。只有 images[0].test 為 true 時才回報「收到 TEST」。若先收到其他圖片、逾時或發生錯誤，只回報「未確認 TEST」並結束。不要讀取圖片、轉述接收資訊、呼叫其他工具、輪詢或重試。")
                            NSPasteboard.general.clearContents()
                            notice = NSPasteboard.general.setString(prompt, forType: .string) ? L("已複製，請貼到 Duet。") : L("無法複製到剪貼簿。")
                        }.buttonStyle(SmallButtonStyle())
                    }
                } else if let code = service.claudeCode {
                    if !service.claudeError.isEmpty { detail(service.claudeError) }
                    diagnostic(service.claudeLastResponse)
                    if canCopy {
                        HStack(spacing: 10) {
                            Text(L("一次性授權碼（10 分鐘內有效）"))
                            Text(verbatim: code).font(Theme.mono(17)).foregroundColor(Theme.rx).privacySensitive()
                        }
                        detail(L("請核對網域，只在上述網域的 NBeeTV 授權頁輸入此碼。請勿貼到聊天或網址中。"))
                    }
                } else {
                    detail(L("授權碼已使用或失效。若 Claude 無法連接，請重新產生授權碼。"))
                }
                Button(L("撤銷並產生新碼")) { confirmRevoke = true }.buttonStyle(SmallButtonStyle())
            }
        }
    }
}
