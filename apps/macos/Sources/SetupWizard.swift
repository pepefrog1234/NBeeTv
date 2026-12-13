// 初次開啟與「設定」共用的精靈。直到按下「儲存設定」才採用選好的音效卡與控制連線。
import SwiftUI

private enum SetupStep: Int, CaseIterable {
    case invite, radio, connection, sound, mode

    var label: String {
        switch self {
        case .invite: return L("設定精靈")
        case .radio: return L("選無線電")
        case .connection: return L("接上設備")
        case .sound: return L("選音效卡")
        case .mode: return L("切換模式")
        }
    }

    var symbol: String {
        switch self {
        case .invite: return "antenna.radiowaves.left.and.right"
        case .radio: return "radio"
        case .connection: return "cable.connector"
        case .sound: return "waveform"
        case .mode: return "dial.medium"
        }
    }
}

private enum SetupWiring: String { case builtin, external, unsure }

struct SetupWizard: View {
    @Environment(\.dismiss) private var dismiss
    let settings: AppSettings
    @State private var step: SetupStep
    @State private var profile: SetupRadioModel
    @State private var wiring: SetupWiring
    @State private var query = ""
    @State private var customName: String
    @State private var comparing = false
    @State private var restrictDiscovery = false
    @State private var observedPort: String
    @State private var customID: Int
    @State private var catalog = SetupRadio.offlineModels
    @State private var ports: [String] = []
    @State private var port = ""
    @State private var baud = 0
    @State private var link: SetupRadioLink?
    @State private var network: Bool
    @State private var networkKind: SetupNetworkKind
    @State private var icomHost: String
    @State private var icomPort: String
    @State private var icomUser: String
    @State private var icomPassword = ""
    @State private var icomLink: SetupIcomLANLink?
    @State private var networkHost: String
    @State private var networkPort: String
    @State private var networkLink: SetupRadioNetworkLink?
    @State private var networkPTT: SetupNetworkPTT = .keep
    @State private var busy = false
    @State private var status = ""
    @State private var operation: Task<Void, Never>?
    @State private var devices: [AudioDevice] = []
    @State private var input = ""
    @State private var output = ""
    @State private var manualMode = false
    @State private var confirmed = false

    init(settings: AppSettings, invitation: Bool) {
        self.settings = settings
        let saved = SetupRadioModel(rawValue: settings.setupProfile)
        let rig = SetupRadioModel.allCases.first { $0.hamlibID == settings.rigModel }
        let profile = saved ?? rig ?? (settings.rigModel > 0 ? .other : .ic7300)
        let custom = saved == .other ? settings.setupOtherRigID : (rig == nil ? settings.rigModel : 0)
        let id = profile.hamlibID ?? (custom > 0 ? custom : nil)
        _profile = State(initialValue: profile)
        _customID = State(initialValue: custom)
        _networkKind = State(initialValue: settings.preferredNetworkKind(for: id))
        let sameIcom = id != nil && settings.setupIcomModel == id
        _icomHost = State(initialValue: sameIcom ? settings.setupIcomHost : "")
        _icomPort = State(initialValue: sameIcom ? settings.setupIcomPort : "50001")
        _icomUser = State(initialValue: sameIcom ? settings.setupIcomUser : "")
        _wiring = State(initialValue: SetupWiring(rawValue: settings.setupOtherWiring) ?? .unsure)
        _customName = State(initialValue: saved == .other ? settings.setupOtherRigName : settings.rigModelName)
        _observedPort = State(initialValue: settings.setupObservedPort)
        _network = State(initialValue: settings.setupViaNetwork)
        let remembered = !settings.setupNetworkHost.isEmpty
        _networkHost = State(initialValue: remembered ? settings.setupNetworkHost : (settings.pttMode == .rigctld ? settings.rigHost : ""))
        _networkPort = State(initialValue: remembered ? settings.setupNetworkPort : (settings.pttMode == .rigctld ? settings.rigPort : "4532"))
        _step = State(initialValue: invitation ? .invite : .radio)
    }

    private var builtin: Bool { profile == .other ? wiring == .builtin : profile.builtinAudio }
    private var unsure: Bool { profile == .other && wiring == .unsure }
    private var directIcom: Bool { network && networkKind == .icom && SetupRadio.supportsIcomLAN(modelID: rigID) }
    private var modeLabel: String { directIcom ? "USB-D" : (profile == .other ? L("數據上邊帶（PKTUSB）") : profile.modeLabel) }
    private var rigID: Int? { profile.hamlibID ?? (customID == 0 ? nil : customID) }
    private var rigName: String {
        if profile != .other { return profile.name }
        if let named = catalog.first(where: { $0.id == customID }) { return named.title }
        return customName.isEmpty ? L("其他型號") : customName
    }
    private var writingMode: Bool { busy && step == .mode }
    private var awaitingNetworkTest: Bool { step == .connection && network && !hasLink }
    private var hasLink: Bool { directIcom ? icomLink != nil : (network ? networkLink != nil : link != nil) }
    private var canSetMode: Bool { directIcom ? icomLink != nil : (network ? networkLink?.supportsDataMode : link?.supportsDataMode) == true }

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 0) {
                VStack(alignment: .leading, spacing: 21) {
                    Label(L("設定精靈"), systemImage: SetupStep.invite.symbol)
                        .font(Theme.ui(16, .semibold)).foregroundStyle(Theme.text)
                    Divider()
                    ForEach(SetupStep.allCases.filter { $0 != .invite }, id: \.rawValue) { item in
                        HStack(spacing: 12) {
                            Image(systemName: item.rawValue < step.rawValue ? "checkmark.circle.fill" : (item == .connection && network ? "network" : item.symbol))
                                .frame(width: 22)
                            Text(item.label)
                        }
                        .font(Theme.ui(14, item == step ? .semibold : .regular))
                        .foregroundStyle(item == step ? Theme.rx : Theme.secondary)
                    }
                    Spacer()
                }
                .padding(24).frame(width: 174, alignment: .leading)
                .background(Theme.panel)
                ScrollView {
                    VStack(alignment: .leading, spacing: 18) { page }
                        .frame(maxWidth: .infinity, alignment: .leading).padding(28)
                }
                .frame(maxWidth: .infinity)
            }
            Rectangle().fill(Theme.separator).frame(height: 1)
            footer.padding(.horizontal, 24).frame(height: 62)
        }
        .frame(width: 715, height: 560)
        .background(Theme.background)
        .foregroundStyle(Theme.text)
        .tint(Theme.rx)
        .preferredColorScheme(.dark)
        .interactiveDismissDisabled(writingMode)
        .onDisappear { operation?.cancel(); icomPassword = "" }
        .task {
            let installed = await Task.detached(priority: .userInitiated) { Hamlib.models() }.value
            if !Task.isCancelled {
                var seen = Set(catalog.map(\.id))
                catalog += installed.filter { seen.insert($0.id).inserted }
            }
        }
    }

    @ViewBuilder private var page: some View {
        switch step {
        case .invite:
            Image(systemName: step.symbol)
                .font(.system(size: 48, weight: .light)).foregroundStyle(Theme.rx)
                .padding(.bottom, 8).accessibilityHidden(true)
            heading(L("要一起設定無線電嗎？"),
                    L("精靈會帶你接好線、找出音效卡，再把無線電切到傳圖片用的模式。"))
            Text(L("隨時可以從「設定」再打開精靈。")).foregroundStyle(Theme.secondary)
        case .radio:
            heading(L("你的無線電是哪一台？"), L("看看機身正面的型號。精靈會依照你選的機種，告訴你要接哪些線。"))
            modelPicker
        case .connection:
            if network {
                if SetupRadio.supportsIcomLAN(modelID: rigID) {
                    Picker(L("選擇接線方式"), selection: Binding(get: { networkKind }, set: { choice in
                        if choice != networkKind {
                            networkEndpointChanged()
                            icomPassword = ""
                            networkKind = choice
                        }
                    })) {
                        Text(L("直接連無線電")).tag(SetupNetworkKind.icom)
                        Text(L("透過 rigctld")).tag(SetupNetworkKind.rigctld)
                    }.pickerStyle(.segmented)
                }
                if directIcom { directIcomPage } else { networkPage }
            } else if comparing {
                SetupDeviceComparison(onConfirm: { selectedPort, rx, tx in
                    restrictDiscovery = true
                    comparing = false
                    observedPort = selectedPort
                    port = selectedPort
                    input = rx
                    output = tx
                    probe()
                }, onManual: {
                    restrictDiscovery = true
                    comparing = false
                    port = SetupRadio.ports().contains(observedPort) ? observedPort : ""
                    probe()
                })
            } else {
                connectionPage
            }
        case .sound:
            heading(network && !directIcom ? L("選擇網路的聲音裝置") : L("讓電腦找到無線電的聲音"), soundInstruction)
            devicePicker(L("接收聲音"), network && !directIcom ? L("電台的聲音會從哪個裝置進入 NBeeTV？") : L("無線電 → 電腦"),
                         devices: inputs, selection: $input)
            devicePicker(L("送出聲音"), network && !directIcom ? L("NBeeTV 的聲音要從哪個裝置送回電台？") : L("電腦 → 無線電"),
                         devices: outputs, selection: $output)
            if !status.isEmpty {
                Text(status).font(Theme.ui(12)).foregroundStyle(Theme.secondary)
            } else if network && (input.isEmpty || output.isEmpty) {
                Text(L("沒選的方向會沿用原本的音效設定。")).font(Theme.ui(12)).foregroundStyle(Theme.secondary)
            } else if !network && (input.isEmpty || output.isEmpty) {
                Text(L("尚未找到合適的裝置。你可以自己選，或接好後再找一次。"))
                    .font(Theme.ui(12)).foregroundStyle(Theme.secondary)
            }
            Button(L("重新尋找")) { refreshAudio() }
        case .mode:
            heading(L("短波各頻段統一用 USB"), modeInstruction)
            if !manualMode && canSetMode {
                if confirmed {
                    statusBox(rigName, detail: L("無線電已確認模式為 %@。", modeLabel), success: true)
                } else {
                    Button(L("用電腦切到 %@", modeLabel)) { switchMode() }
                        .disabled(busy)
                    if busy || !status.isEmpty { statusBox(rigName, detail: status, success: false) }
                    Button(L("用機身按鍵設定")) { manualMode = true; status = "" }.disabled(busy)
                }
            } else {
                statusBox(L("在機身上切換模式"), detail: manualInstruction, success: false)
            }
            Text(L("確認下面的裝置後，按「儲存設定」回到主畫面。")).font(Theme.ui(13))
            Grid(alignment: .leading, horizontalSpacing: 18, verticalSpacing: 5) {
                GridRow {
                    Text(directIcom ? L("無線電的 IP 位址") : (network ? L("控制服務的位址") : L("控制線"))).foregroundStyle(Theme.secondary)
                    if directIcom {
                        Text(icomLink.map { "\($0.host)  ·  UDP \($0.port)" } ?? L("尚未選擇"))
                    } else if network {
                        Text(networkLink.map(endpointText) ?? L("尚未選擇"))
                    } else {
                        Text(link?.port ?? (observedPort.isEmpty ? L("尚未選擇") : observedPort))
                    }
                }
                GridRow {
                    Text(L("接收聲音")).foregroundStyle(Theme.secondary)
                    Text(inputs.first { $0.uid == input }?.name ?? L("尚未選擇"))
                }
                GridRow {
                    Text(L("送出聲音")).foregroundStyle(Theme.secondary)
                    Text(outputs.first { $0.uid == output }?.name ?? L("尚未選擇"))
                }
                if network {
                    GridRow {
                        Text(L("PTT 控制")).foregroundStyle(Theme.secondary)
                        Text(proposedPTT)
                    }
                }
            }.font(Theme.ui(12))
            if networkLink != nil && networkPTT == .enable {
                Text(L("儲存後，發射時會透過這個網路連線控制收發（PTT）。")).font(Theme.ui(13))
            }
            if !confirmed {
                Text(L("如果還沒接好，可以先儲存，稍後再切換模式。"))
                    .font(Theme.ui(12)).foregroundStyle(Theme.secondary)
            }
        }
    }

    private var visibleModels: [Hamlib.Model] {
        let results = catalog.filter { SetupRadio.matches($0, query: query) }
        // 列表開頭保留原先選好的型號，換一個不在前三項的電台時也看得到目前選擇。
        guard query.isEmpty, let selected = results.first(where: { $0.id == rigID }) else { return results }
        return [selected] + results.filter { $0.id != selected.id }
    }

    @ViewBuilder private var modelPicker: some View {
        TextField(L("輸入廠牌或型號，例如 FT-891"), text: $query)
            .accessibilityLabel(L("搜尋型號"))
        let results = visibleModels
        if results.isEmpty {
            Text(L("沒有符合的型號")).foregroundStyle(Theme.secondary)
        } else {
            ScrollView {
                LazyVStack(alignment: .leading, spacing: 3) {
                    ForEach(results, id: \.id) { radio in
                        Button {
                            selectRadio(radio)
                        } label: {
                            HStack {
                                Text(radio.title)
                                if radio.id == SetupRadioModel.ic705.hamlibID {
                                    Text(L("USB 音效卡或 Wi-Fi")).font(Theme.ui(12)).foregroundStyle(Theme.secondary)
                                }
                                Spacer()
                                if radio.id == rigID { Image(systemName: "checkmark").foregroundStyle(Theme.rx) }
                            }
                            .padding(.horizontal, 10).padding(.vertical, 6)
                            .background(RoundedRectangle(cornerRadius: 5).fill(radio.id == rigID ? Theme.rxPill : Theme.panel))
                            .contentShape(Rectangle())
                        }
                        .buttonStyle(.plain)
                        .accessibilityAddTraits(radio.id == rigID ? .isSelected : [])
                    }
                }
            }
            .frame(height: min(120, CGFloat(results.count) * 35))
        }
        Button(L("找不到我的型號")) { selectRadio(nil) }
        Picker(L("選擇接線方式"), selection: $network) {
            Text(L("USB／介面盒")).tag(false)
            Text(L("Wi-Fi／網路線")).tag(true)
        }
        .pickerStyle(.segmented)
        .onChange(of: network) { _, _ in
            resetConnection()
            icomPassword = ""
        }
        if profile == .other {
            if customID == 0 {
                TextField(L("無線電型號（選填）"), text: $customName)
                    .onChange(of: customName) { _, _ in resetConnection() }
            }
            if !network {
                Picker(L("選擇接線方式"), selection: $wiring) {
                    Text(L("內建 USB 音效卡")).tag(SetupWiring.builtin)
                    Text(L("另接音效卡或介面盒")).tag(SetupWiring.external)
                    Text(L("我不確定")).tag(SetupWiring.unsure)
                }.onChange(of: wiring) { _, _ in resetConnection() }
            }
        }
    }

    private func selectRadio(_ radio: Hamlib.Model?) {
        let id = radio?.id
        let selected = SetupRadioModel.allCases.first { $0 != .other && $0.hamlibID == id } ?? .other
        let name = radio?.title ?? query.trimmingCharacters(in: .whitespacesAndNewlines)
        if id != rigID || selected != profile || (radio == nil && customName != name) {
            resetConnection()
            profile = selected
            customID = selected == .other ? id ?? 0 : 0
            customName = name
            wiring = .unsure
            networkKind = settings.preferredNetworkKind(for: id)
            let sameIcom = id != nil && settings.setupIcomModel == id
            icomHost = sameIcom ? settings.setupIcomHost : ""
            icomPort = sameIcom ? settings.setupIcomPort : "50001"
            icomUser = sameIcom ? settings.setupIcomUser : ""
            icomPassword = ""
        }
        query = ""
    }

    private var networkInstruction: String {
        switch rigID {
        case 3085: return L("IC-705 可用 Wi-Fi。先開啟電台的 WLAN，讓電台和電腦連到同一個區域網路。")
        case 3078, 3081, 2041: return L("%@ 可用網路線。把電台接到路由器，並讓電腦連到同一個區域網路。", rigName)
        case 3073, 1036: return L("這台無線電需要電腦幫忙連上網路。請把無線電接到一台電腦，並讓兩台電腦連到同一個區域網路。")
        default: return L("讓這台電腦和無線電（或接著無線電的電腦）連到同一個區域網路。")
        }
    }

    @ViewBuilder private var directIcomPage: some View {
        heading(L("直接連上 Icom 無線電"), rigID == SetupRadioModel.ic705.hamlibID
                ? L("先讓電腦和電台連到同一個網路。在電台選 SET → WLAN Set → Remote Settings，確認 Network Control 為 ON。若剛開啟，請重新啟動電台。")
                : L("先讓電腦和電台連到同一個網路。在電台選 SET → Network，確認 Network Control 為 ON。若剛開啟，請重新啟動電台。"))
        VStack(alignment: .leading, spacing: 9) {
            Text(L("請從無線電的網路設定查看 IP 位址。控制連接埠通常是 50001。"))
                .font(Theme.ui(13)).foregroundStyle(Theme.secondary)
            HStack(alignment: .top, spacing: 12) {
                VStack(alignment: .leading, spacing: 4) {
                    Text(L("無線電的 IP 位址")).font(Theme.ui(12, .semibold))
                    TextField("192.168.1.20", text: networkField($icomHost, onEdit: icomEndpointChanged))
                        .accessibilityLabel(L("無線電的 IP 位址"))
                }
                VStack(alignment: .leading, spacing: 4) {
                    Text(L("控制連接埠（UDP）")).font(Theme.ui(12, .semibold))
                    TextField("50001", text: networkField($icomPort, onEdit: icomEndpointChanged))
                        .accessibilityLabel(L("控制連接埠（UDP）"))
                }.frame(width: 150)
            }
        }
        VStack(alignment: .leading, spacing: 9) {
            Text(L("請填電台的網路帳號（例如 Network User1）與密碼。密碼只在這次設定使用。"))
                .font(Theme.ui(13)).foregroundStyle(Theme.secondary)
            HStack(alignment: .top, spacing: 12) {
                VStack(alignment: .leading, spacing: 4) {
                    Text(L("遠端帳號")).font(Theme.ui(12, .semibold))
                    TextField("", text: networkField($icomUser, onEdit: resetNetworkVerification))
                        .accessibilityLabel(L("遠端帳號"))
                }
                VStack(alignment: .leading, spacing: 4) {
                    Text(L("遠端密碼")).font(Theme.ui(12, .semibold))
                    SecureField("", text: networkField($icomPassword, onEdit: resetNetworkVerification))
                        .privacySensitive()
                        .accessibilityLabel(L("遠端密碼"))
                }
            }
        }
        networkTestButton(L("測試無線電連線"), action: probeDirectIcom)
        if let verified = icomLink {
            let mhz = String(format: "%.3f MHz", verified.frequency / 1_000_000)
            statusBox(L("電台已透過網路回覆。"), detail: "\(verified.host)  ·  UDP \(verified.port)  ·  \(mhz)", success: true)
        } else if busy || !status.isEmpty {
            statusBox(L("測試無線電連線"), detail: status, success: false)
        }
    }

    private func probeDirectIcom() {
        resetNetworkVerification()
        guard let selected = rigID, directIcom else { return }
        busy = true
        status = L("正在登入並讀取電台頻率…")
        let host = icomHost, port = icomPort, user = icomUser, pass = icomPassword
        operation = Task { @MainActor in
            do {
                let verified = try await SetupRadio.probeIcomLAN(host: host, port: port, username: user, password: pass, modelID: selected)
                guard !Task.isCancelled else { return }
                icomLink = verified
                status = ""
            } catch {
                guard !Task.isCancelled else { return }
                status = icomFailure(error, fallback: L("還沒讀到頻率。請確認 IP 位址、控制連接埠，以及無線電是否開啟遠端控制。"))
            }
            busy = false
        }
    }

    private func icomFailure(_ error: Error, fallback: String) -> String {
        switch error as? SetupIcomLANError {
        case .invalidEndpoint: return L("請確認無線電的位址，並填入 1 到 65534 之間的控制連接埠。")
        case .credentialsRequired: return L("請填電台的網路帳號（例如 Network User1）與密碼。密碼只在這次設定使用。")
        case .invalidCredentials: return L("帳號與密碼各限 1 到 16 個英文字母、數字或半形符號。")
        case .authentication: return L("無線電拒絕登入。請檢查遠端帳號與密碼。")
        case .modelMismatch: return L("無法確認是哪一台電台。請核對型號和 IP 位址，並確認電台使用原廠的 CI-V 位址。")
        default: return fallback
        }
    }

    @ViewBuilder private var networkPage: some View {
        heading(L("透過網路連接無線電"), networkInstruction)
        Text(L("先用 wfview 或其他支援 rigctld 的軟體連上無線電，精靈就能透過它讀取頻率。"))
            .font(Theme.ui(13)).foregroundStyle(Theme.secondary)
        VStack(alignment: .leading, spacing: 9) {
            Text(L("位址請填執行控制服務的設備。服務在這台電腦時填 127.0.0.1。Hamlib 預設用 4532，wfview 預設用 4533。"))
                .font(Theme.ui(13))
            HStack(alignment: .top, spacing: 12) {
                VStack(alignment: .leading, spacing: 4) {
                    Text(L("控制服務的位址")).font(Theme.ui(12, .semibold))
                    TextField("192.168.1.20", text: networkField($networkHost))
                        .accessibilityLabel(L("控制服務的位址"))
                }
                VStack(alignment: .leading, spacing: 4) {
                    Text(L("連接埠")).font(Theme.ui(12, .semibold))
                    TextField("4532", text: networkField($networkPort))
                        .accessibilityLabel(L("連接埠"))
                }.frame(width: 102)
            }
            networkTestButton(L("測試網路連線"), action: probeNetwork)
        }
        if let verified = networkLink {
            let mhz = String(format: "%.3f MHz", verified.frequency / 1_000_000)
            statusBox(L("電台已透過網路回覆。"), detail: [verified.modelName, endpointText(verified), mhz].compactMap { $0 }.joined(separator: "  ·  "), success: true)
            if verified.canSetPtt {
                Toggle(L("發射時也用網路控制收發（PTT）"), isOn: Binding(
                    get: { networkPTT == .enable }, set: { enabled in
                        if enabled { networkPTT = .enable }
                        else { networkPTT = settings.networkPTTMatches(host: verified.host, port: verified.port) ? .disableMatching : .keep }
                    }
                ))
                if settings.networkPTTMatches(host: verified.host, port: verified.port) {
                    Text(L("若要改用 VOX，請取消勾選，並在電台上開啟 VOX。")).font(Theme.ui(12)).foregroundStyle(Theme.secondary)
                }
            } else {
                Text(L("這個連線無法控制發射。你可以繼續設定聲音。")).font(Theme.ui(12)).foregroundStyle(Theme.secondary)
            }
        } else if busy || !status.isEmpty {
            statusBox(L("測試網路連線"), detail: status, success: false)
        }
        VStack(alignment: .leading, spacing: 8) {
            Text(L("在 wfview 連上無線電，再到 Settings → External Control 勾選 Enable RigCtld。"))
                .font(Theme.ui(12)).foregroundStyle(Theme.secondary)
            HStack(spacing: 16) {
                Button(L("使用這台電腦的 wfview")) {
                    networkEndpointChanged()
                    networkHost = "127.0.0.1"
                    networkPort = "4533"
                }
                Link(L("wfview 設定說明"), destination: URL(string: "https://wfview.org/wfview-user-manual/hamlib-rigctld-emulation/")!)
            }
        }
    }

    private func networkTestButton(_ title: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Text(title).font(Theme.ui(14, .semibold))
                .foregroundStyle(awaitingNetworkTest ? Theme.well : Theme.text)
                .padding(.horizontal, 16).padding(.vertical, 7)
                .background(RoundedRectangle(cornerRadius: 7).fill(awaitingNetworkTest ? Theme.rx : Theme.button))
        }
        .buttonStyle(.plain)
        .keyboardShortcut(awaitingNetworkTest ? .defaultAction : nil)
        .disabled(busy)
    }

    private func icomEndpointChanged() {
        networkEndpointChanged()
        icomPassword = ""
    }

    private func networkField(_ field: Binding<String>, onEdit: (() -> Void)? = nil) -> Binding<String> {
        let invalidate = onEdit ?? networkEndpointChanged
        return Binding(get: { field.wrappedValue }, set: { value in
            if value != field.wrappedValue {
                invalidate()
                field.wrappedValue = value
            }
        })
    }

    private var proposedPTT: String {
        if !directIcom, let verified = networkLink {
            if networkPTT == .enable { return "rigctld \(endpointText(verified))" }
            if networkPTT == .disableMatching { return L("不控制（VOX）") }
        }
        return settings.pttSummary
    }

    private func endpointText(_ verified: SetupRadioNetworkLink) -> String {
        let host = verified.host.contains(":") ? "[\(verified.host)]" : verified.host
        return "\(host):\(verified.port)"
    }

    private func networkEndpointChanged() {
        resetNetworkVerification()
        input = ""
        output = ""
    }

    private func resetNetworkVerification() {
        cancelOperation()
        networkLink = nil
        icomLink = nil
        networkPTT = .keep
        confirmed = false
        manualMode = false
    }

    private func probeNetwork() {
        resetNetworkVerification()
        busy = true
        status = L("正在讀取電台頻率…")
        let host = networkHost, service = networkPort, selected = rigID
        operation = Task { @MainActor in
            do {
                let verified = try await SetupRadio.probeNetwork(host: host, port: service, modelID: selected)
                guard !Task.isCancelled else { return }
                networkLink = verified
                if verified.canSetPtt && settings.networkPTTMatches(host: verified.host, port: verified.port) { networkPTT = .enable }
                status = ""
            } catch {
                guard !Task.isCancelled else { return }
                status = (error as? SetupRadioError) == .invalidEndpoint
                    ? L("請填入有效的位址與連接埠（1–65535）。") : L("還沒讀到電台頻率。請確認位址、連接埠和控制服務，再試一次。")
            }
            busy = false
        }
    }

    @ViewBuilder private var connectionPage: some View {
        heading(unsure ? L("接上設備") : (builtin ? L("接上無線電") : L("接上介面盒")), connectionInstruction)
        if let link {
            let frequency = String(format: "%.3f MHz", link.frequency / 1_000_000)
            statusBox(L("無線電已回覆"), detail: "\(link.port)  ·  \(link.baud) bps  ·  \(frequency)", success: true)
        } else {
            statusBox(busy ? L("尋找控制連線") : L("控制線"), detail: status, success: false)
        }
        HStack {
            Picker(L("控制線"), selection: $port) {
                Text(L("自動尋找")).tag("")
                ForEach(ports, id: \.self) { Text($0).tag($0) }
            }
            .labelsHidden().accessibilityLabel(L("控制線"))
            Picker(L("序列速率"), selection: $baud) {
                Text(L("自動尋找")).tag(0)
                ForEach(Hamlib.baudRates, id: \.self) { Text("\($0) bps").tag($0) }
            }
            .accessibilityLabel(L("序列速率"))
            Button(L("重新尋找")) { probe() }.disabled(busy)
        }
        .disabled(rigID == nil)
        .onChange(of: port) { _, _ in probe() }
        .onChange(of: baud) { _, _ in probe() }
        if unsure { Button(L("重新比對")) { startComparison() } }
    }

    private func startComparison() {
        resetConnection()
        comparing = true
    }

    private var connectionInstruction: String {
        if unsure { return L("如果有控制線，精靈會嘗試讀取無線電的頻率。沒有控制線也可以繼續設定聲音。") }
        if builtin { return L("打開無線電，用一條能傳資料的 USB 線，把無線電的 USB 插孔接到電腦。") }
        if profile == .ft891 { return L("FT-891 的 USB 線負責控制。聲音要另外經過介面盒，接到機背的 DATA 插孔。") }
        return L("把介面盒接到電腦，再把聲音線接到無線電。要讓電腦切換模式，還要接上控制線。")
    }

    private var soundInstruction: String {
        if directIcom { return L("直接連線可以讀取頻率、切換模式。收送聲音要另外接 USB 或音效卡，也可以稍後設定。") }
        if network { return L("先在遠端控制軟體設定聲音，再選與它相連的虛擬音效卡。接收和送出可以分開設定。") }
        if unsure { return L("請確認接收和送出聲音要用的裝置。你可以分開選擇。") }
        if builtin { return L("精靈會找名稱像 USB Audio CODEC 的裝置。請確認下面兩個方向都接對了。") }
        return L("請選介面盒的聲音裝置。接收和送出可以顯示不同名稱。")
    }

    private var manualInstruction: String {
        switch profile {
        case .ft891: return L("在機身選擇 DATA 模式，再把選單 08-12 的 DATA BFO 設為 USB。螢幕會顯示 D-U。")
        case .other: return L("請在無線電的模式選單選擇上邊帶數據模式，常見名稱是 USB-D 或 DATA-U。")
        case .ic7300, .ic705: return L("點一下無線電螢幕上的模式，選 USB，再點 DATA，直到螢幕顯示 USB-D。")
        }
    }

    private var modeInstruction: String {
        if canSetMode, !manualMode {
            if network { return L("%@ 適合傳送電腦的聲音。可以透過網路切換，也可以使用電台的模式選單。", modeLabel) }
            return L("%@ 適合傳送電腦的聲音。你可以讓電腦透過控制線（CAT）切換，或在機身上操作。", modeLabel)
        }
        return rigName
    }

    private func heading(_ title: String, _ body: String) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            Text(title).font(Theme.ui(25, .bold)).accessibilityAddTraits(.isHeader)
            Text(body).font(Theme.ui(14)).lineSpacing(3).foregroundStyle(Theme.secondary)
        }.fixedSize(horizontal: false, vertical: true)
    }

    private func statusBox(_ title: String, detail: String, success: Bool) -> some View {
        HStack(alignment: .top, spacing: 12) {
            if busy {
                ProgressView().controlSize(.small)
            } else {
                Image(systemName: success ? "checkmark.circle.fill" : (network && step == .connection ? "network" : step.symbol)).foregroundStyle(Theme.rx)
            }
            VStack(alignment: .leading, spacing: 4) {
                Text(title).font(Theme.ui(14, .semibold))
                Text(detail).font(Theme.ui(13)).foregroundStyle(Theme.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
            Spacer(minLength: 0)
        }
        .padding(15)
        .background(RoundedRectangle(cornerRadius: 8).fill(success ? Theme.rxPill : Theme.panel))
    }

    private func devicePicker(_ title: String, _ direction: String, devices: [AudioDevice],
                              selection: Binding<String>) -> some View {
        HStack(spacing: 14) {
            VStack(alignment: .leading, spacing: 4) {
                Text(title).font(Theme.ui(14, .semibold))
                Text(direction).font(Theme.ui(12)).foregroundStyle(Theme.secondary)
            }
            Spacer()
            Picker(title, selection: selection) {
                Text(L("請選擇裝置")).tag("")
                ForEach(devices) { device in
                    let sameName = devices.filter { $0.name == device.name }.count > 1
                    Text(sameName ? "\(device.name) · \(device.id)" : device.name).tag(device.uid)
                }
            }.labelsHidden().frame(maxWidth: 260)
        }
        .padding(12)
        .background(RoundedRectangle(cornerRadius: 8).fill(Theme.panel))
    }

    private var footer: some View {
        HStack {
            Button(step == .invite ? L("稍後再說") : L("取消")) { dismiss() }.disabled(writingMode)
            Spacer()
            if step.rawValue > SetupStep.radio.rawValue {
                Button(L("上一步")) { move(to: SetupStep(rawValue: step.rawValue - 1)!) }
                    .disabled(writingMode)
            }
            if !comparing || step != .connection {
                Button(action: advance) {
                    Text(nextLabel).font(Theme.ui(14, .semibold)).foregroundStyle(awaitingNetworkTest ? Theme.text : Theme.well)
                        .padding(.horizontal, 18).padding(.vertical, 8)
                        .background(RoundedRectangle(cornerRadius: 7).fill(awaitingNetworkTest ? Theme.button : Theme.rx))
                }
                .buttonStyle(.plain)
                .keyboardShortcut(awaitingNetworkTest ? nil : .defaultAction)
                .disabled(writingMode || (step == .radio && !query.isEmpty && !visibleModels.contains { $0.id == rigID }))
            }
        }
    }

    private var nextLabel: String {
        switch step {
        case .invite: return L("開始設定")
        case .connection where awaitingNetworkTest: return L("稍後設定控制連線")
        case .connection where !hasLink: return L("用機身按鍵設定")
        case .sound where input.isEmpty && output.isEmpty: return L("稍後設定音效卡")
        case .mode: return L("儲存設定")
        default: return L("下一步")
        }
    }

    private func advance() {
        if step == .mode { save(); return }
        if step == .connection { manualMode = !hasLink }
        if let next = SetupStep(rawValue: step.rawValue + 1) { move(to: next) }
    }

    private func move(to next: SetupStep) {
        cancelOperation()
        step = next
        if next == .connection && !network {
            if unsure && !restrictDiscovery {
                comparing = true
            } else {
                comparing = false
                probe()
            }
        }
        if next == .sound { refreshAudio() }
    }

    private func cancelOperation() {
        operation?.cancel()
        operation = nil
        busy = false
        status = ""
    }

    private func resetConnection() {
        resetNetworkVerification()
        link = nil
        comparing = false
        restrictDiscovery = false
        observedPort = ""
        port = ""
        baud = 0
        input = ""
        output = ""
    }

    private func probe() {
        cancelOperation()
        link = nil
        confirmed = false
        ports = SetupRadio.ports()
        guard rigID != nil else {
            status = L("選好型號後，精靈才能試連線。你也可以直接用機身按鍵設定。")
            return
        }
        let candidates = port.isEmpty ? (restrictDiscovery ? [] : SetupRadio.likelyPorts()) : ports.filter { $0 == port }
        busy = true
        status = L("精靈正在嘗試不同的連線速率，等無線電回覆。")
        let selectedBaud = baud == 0 ? nil : baud
        operation = Task { @MainActor in
            do {
                let result = try await SetupRadio.probe(model: profile, ports: candidates, baud: selectedBaud, hamlibID: rigID)
                guard !Task.isCancelled else { return }
                link = result
                status = ""
            } catch {
                guard !Task.isCancelled else { return }
                switch error as? SetupRadioError {
                case .noPorts: status = L("找不到控制線。接好 USB 線後，再找一次。")
                case .hamlibMissing: status = L("這台電腦需要安裝 Hamlib 才能控制無線電。也可以先用機身按鍵設定。")
                default: status = L("無線電還沒回覆。請確認已開機，並關閉正在控制它的其他軟體。")
                }
            }
            busy = false
        }
    }

    private var inputs: [AudioDevice] { devices.filter { $0.inputChannels > 0 } }
    private var outputs: [AudioDevice] { devices.filter { $0.outputChannels > 0 } }

    private func refreshAudio() {
        devices = AudioDevices.all()
        if restrictDiscovery || network {
            if !inputs.contains(where: { $0.uid == input }) { input = "" }
            if !outputs.contains(where: { $0.uid == output }) { output = "" }
            status = ""
            return
        }
        let savedProfile = settings.setupProfile
        let sameOther = customID == settings.setupOtherRigID && (customID != 0 || customName == settings.setupOtherRigName)
        let sameProfile = savedProfile == profile.rawValue && (profile != .other || sameOther)
        let reuse = !settings.setupViaNetwork && (sameProfile || (savedProfile.isEmpty && rigID == settings.rigModel))
        input = match(in: inputs, current: input, saved: reuse ? settings.inputDeviceUID : "")
        output = match(in: outputs, current: output, saved: reuse ? settings.outputDeviceUID : "")
        status = ""
    }

    private func match(in list: [AudioDevice], current: String, saved: String) -> String {
        for uid in [current, saved] where !uid.isEmpty && list.contains(where: { $0.uid == uid }) { return uid }
        let radio = profile == .ic705 ? "ic705" : profile == .ic7300 ? "ic7300" : ""
        let scored = list.map { device -> (AudioDevice, Int) in
            let name = device.name.lowercased().filter { $0.isLetter || $0.isNumber }
            if !radio.isEmpty && name.contains(radio) { return (device, 2) }
            let names = ["usbaudiocodec", "signalink", "digirig", "scu17"]
            return (device, names.contains(where: { name.contains($0) }) ? 1 : 0)
        }
        guard let best = scored.map({ $0.1 }).max(), best > 0 else { return "" }
        let choices = scored.filter { $0.1 == best }
        return choices.count == 1 ? choices[0].0.uid : ""
    }

    private func switchMode() {
        cancelOperation()
        busy = true
        status = L("正在切換，等無線電回覆…")
        operation = Task { @MainActor in
            do {
                if directIcom, let icomLink {
                    let updated = try await SetupRadio.setIcomDataMode(icomLink, username: icomUser, password: icomPassword)
                    guard !Task.isCancelled else { return }
                    guard updated.isUSBData else { throw SetupIcomLANError.modeUnconfirmed }
                    self.icomLink = updated
                } else if network, !directIcom, let networkLink {
                    try await SetupRadio.setNetworkDataMode(networkLink)
                } else if !network, let link {
                    try await SetupRadio.setDataMode(model: profile, link: link, hamlibID: rigID)
                } else {
                    throw SetupRadioError.unsupported
                }
                guard !Task.isCancelled else { return }
                confirmed = true
            } catch {
                guard !Task.isCancelled else { return }
                let fallback = L("還沒確認模式。請看機身螢幕，或再試一次。")
                status = directIcom ? icomFailure(error, fallback: fallback) : fallback
            }
            busy = false
        }
    }

    private func save() {
        let available = AudioDevices.all()
        guard input.isEmpty || available.contains(where: { $0.uid == input && $0.inputChannels > 0 }),
              output.isEmpty || available.contains(where: { $0.uid == output && $0.outputChannels > 0 }) else {
            move(to: .sound)
            status = L("先前選的音效卡已移除。請重新選擇音效卡。")
            return
        }
        settings.setupProfile = profile.rawValue
        settings.setupViaNetwork = network
        if network {
            settings.setupNetworkKindModel = rigID ?? 0
            settings.setupNetworkKind = directIcom ? .icom : .rigctld
        }
        settings.setupObservedPort = network ? "" : observedPort
        if profile == .other {
            settings.setupOtherWiring = wiring.rawValue
            settings.setupOtherRigName = rigName == L("其他型號") ? "" : rigName
            settings.setupOtherRigID = customID
        }
        if !input.isEmpty { settings.inputDeviceUID = input }
        if !output.isEmpty { settings.outputDeviceUID = output }
        if directIcom, let verified = icomLink {
            settings.saveVerifiedIcom(verified, username: icomUser)
        } else if network, !directIcom, let verified = networkLink {
            settings.saveVerifiedNetwork(host: verified.host, port: verified.port, ptt: verified.canSetPtt ? networkPTT : .keep)
        } else if !network, let link, let rigID, settings.pttMode != .serial || settings.serialPort.isEmpty || settings.serialPort == link.port {
            settings.rigModel = rigID
            settings.rigModelName = rigName
            settings.serialPort = link.port
            settings.serialBaud = link.baud
        }
        dismiss()
    }
}

/// 三次都取當下的裝置清單。比對結果留在這一頁，使用者確認後才交給連線、音訊步驟。
private struct SetupDeviceComparison: View {
    let onConfirm: (String, String, String) -> Void
    let onManual: () -> Void

    private enum Stage { case connected, unplugged, replugged, review }
    @State private var stage: Stage = .connected
    @State private var connected: SetupRadioInventory?
    @State private var unplugged: SetupRadioInventory?
    @State private var result: SetupRadioCandidates?
    @State private var currentAudio: [AudioDevice] = []
    @State private var port = ""
    @State private var input = ""
    @State private var output = ""
    @State private var message = ""
    @State private var removed: SetupRadioCandidates?

    var body: some View {
        VStack(alignment: .leading, spacing: 15) {
            Text(L("用插拔找出裝置")).font(Theme.ui(25, .bold)).accessibilityAddTraits(.isHeader)
            switch stage {
            case .connected:
                Text(L("先把無線電或介面盒接到電腦，並打開無線電。"))
                Button(L("已接好，開始比對")) {
                    connected = SetupRadioInventory.capture()
                    stage = .unplugged
                }
            case .unplugged:
                Text(L("現在只拔掉無線電或介面盒連到電腦的 USB 線。"))
                Button(L("已拔掉，檢查變化")) { recordUnplug() }
            case .replugged:
                Text(L("把剛才的 USB 線插回原來的插孔，等幾秒鐘。"))
                if let removed, let connected {
                    let ids = Set(removed.inputs + removed.outputs)
                    let names = connected.audio.filter { ids.contains($0.uid) }.map(\.name)
                    VStack(alignment: .leading, spacing: 5) {
                        Text(L("拔線後消失的裝置")).font(Theme.ui(12)).foregroundStyle(Theme.secondary)
                        Text((removed.ports + names).joined(separator: "\n")).font(Theme.ui(14))
                    }
                }
                Button(L("已插回，找出裝置")) { inspectReplug() }
            case .review:
                if let result {
                    Text(L("請確認下面列出的是剛才插回的裝置。"))
                    candidateRow(L("控制線"), options: result.ports, selection: $port, isAudio: false)
                    candidateRow(L("接收聲音"), options: result.inputs, selection: $input, isAudio: true)
                    candidateRow(L("送出聲音"), options: result.outputs, selection: $output, isAudio: true)
                    HStack {
                        Button(L("確認使用這些裝置")) { confirm() }
                            .disabled(port.isEmpty && input.isEmpty && output.isEmpty)
                        Button(L("重新尋找")) { inspectReplug() }
                    }
                }
            }
            if !message.isEmpty {
                Text(message).font(Theme.ui(13)).foregroundStyle(Theme.secondary)
            }
            Divider()
            HStack {
                if stage != .connected {
                    Button(L("重新比對")) {
                        stage = .connected
                        result = nil
                        message = ""
                        (port, input, output) = ("", "", "")
                    }
                }
                Button(L("改用手動選擇"), action: onManual)
            }
        }
        .fixedSize(horizontal: false, vertical: true)
    }

    private func candidateRow(_ label: String, options: [String], selection: Binding<String>,
                              isAudio: Bool) -> some View {
        HStack {
            Text(label).font(Theme.ui(13, .semibold))
            Spacer(minLength: 8)
            if options.count > 1 {
                Picker(label, selection: selection) {
                    Text(L("有多個裝置，請選一個")).tag("")
                    ForEach(options, id: \.self) { id in
                        Text(deviceLabel(id, isAudio: isAudio)).tag(id)
                    }
                }.labelsHidden()
            } else if let only = options.first {
                Text(deviceLabel(only, isAudio: isAudio)).textSelection(.enabled)
            } else {
                Text(L("未找到")).foregroundStyle(Theme.tertiary)
            }
        }
        .padding(10).background(RoundedRectangle(cornerRadius: 6).fill(Theme.panel))
    }

    private func deviceLabel(_ id: String, isAudio: Bool) -> String {
        guard isAudio, let device = currentAudio.first(where: { $0.uid == id }) else { return id }
        return currentAudio.contains { $0.name == device.name && $0.uid != id }
            ? "\(device.name) · \(device.id)" : device.name
    }

    private func recordUnplug() {
        guard let connected else { return }
        let now = SetupRadioInventory.capture()
        let remainingInputs = Set(now.audio.filter { $0.inputChannels > 0 }.map(\.uid))
        let remainingOutputs = Set(now.audio.filter { $0.outputChannels > 0 }.map(\.uid))
        let missing = SetupRadioCandidates(
            ports: connected.ports.filter { !now.ports.contains($0) },
            inputs: connected.audio.filter { $0.inputChannels > 0 && !remainingInputs.contains($0.uid) }.map(\.uid),
            outputs: connected.audio.filter { $0.outputChannels > 0 && !remainingOutputs.contains($0.uid) }.map(\.uid)
        )
        guard !missing.ports.isEmpty || !missing.inputs.isEmpty || !missing.outputs.isEmpty else {
            message = L("裝置清單沒有變化。請檢查 USB 線，再試一次。")
            return
        }
        removed = missing
        unplugged = now
        message = ""
        stage = .replugged
    }

    private func inspectReplug() {
        guard let connected, let unplugged, let removed else { return }
        let now = SetupRadioInventory.capture()
        let found = SetupRadio.reconnected(before: connected, unplugged: unplugged, replugged: now)
        let partial = found.ports.count < removed.ports.count ||
            found.inputs.count < removed.inputs.count || found.outputs.count < removed.outputs.count
        message = partial ? L("有些裝置還沒回來。請確認已接好，再試一次。") : ""
        guard !found.ports.isEmpty || !found.inputs.isEmpty || !found.outputs.isEmpty else {
            stage = .replugged
            result = nil
            port = ""; input = ""; output = ""
            return
        }
        func choose(_ previous: String, from choices: [String]) -> String {
            choices.contains(previous) ? previous : (choices.count == 1 ? choices[0] : "")
        }
        port = choose(port, from: found.ports)
        input = choose(input, from: found.inputs)
        output = choose(output, from: found.outputs)
        currentAudio = now.audio
        result = found
        stage = .review
    }

    private func confirm() {
        guard let previous = result else { return }
        let oldPort = port, oldInput = input, oldOutput = output
        inspectReplug()
        guard let current = result,
              Set(previous.ports) == Set(current.ports), Set(previous.inputs) == Set(current.inputs),
              Set(previous.outputs) == Set(current.outputs), oldPort == port, oldInput == input, oldOutput == output else { return }
        onConfirm(port, input, output)
    }
}
