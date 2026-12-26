// 開啟面板時讀取一次電台。只有送出頻率或點選其他模式才會寫入。
import CNBTV
import SwiftUI

enum CATTarget: Hashable {
    case serial(model: Int32, port: String, baud: Int)
    case rigctld(host: String, port: String)

    init?(_ settings: AppSettings) {
        switch settings.pttMode {
        case .cat:
            guard let id = Int32(exactly: settings.rigModel),
                  id == 1 || (id >= 100 && !settings.serialPort.isEmpty) else { return nil }
            self = .serial(model: id, port: settings.serialPort, baud: settings.serialBaud)
        case .rigctld:
            guard !settings.rigHost.isEmpty, let port = UInt16(settings.rigPort), port > 0 else { return nil }
            self = .rigctld(host: settings.rigHost, port: String(port))
        case .none, .serial:
            return nil
        }
    }

    static let modes = [NBTV_CAT_PKTUSB, NBTV_CAT_PKTFM]

    static func title(_ mode: Int) -> String {
        switch mode {
        case NBTV_CAT_USB: return "USB"
        case NBTV_CAT_PKTUSB: return "USB-D"
        case NBTV_CAT_FM: return "FM"
        case NBTV_CAT_PKTFM: return "FM-D"
        case NBTV_CAT_LSB: return "LSB"
        case NBTV_CAT_PKTLSB: return "LSB-D"
        default: return "—"
        }
    }

    static func isLSB(_ mode: Int) -> Bool {
        mode == NBTV_CAT_LSB || mode == NBTV_CAT_PKTLSB
    }

    static func kHz(_ hz: Int64) -> String {
        hz > 0 ? "\(hz / 1000)." + String(format: "%03d", Int(hz % 1000)) : ""
    }

    var network: Bool {
        if case .rigctld = self { return true }
        return false
    }

    /// Reporter 不需要列舉模式或寫入能力。序列埠仍交由 Hamlib 獨占，讓發射優先。
    func readFrequency(_ token: Progress) -> Int64 {
        guard !token.isCancelled else { return 0 }
        switch self {
        case let .rigctld(host, port):
            return nbtv_cat_read_frequency(host, port)
        case let .serial(model, port, baud):
            return (try? HamlibPTT.withCATPort(model: Int(model), port: port, baud: baud, cancellation: token) { tcp in
                token.isCancelled ? 0 : nbtv_cat_read_frequency("127.0.0.1", String(tcp))
            }) ?? 0
        }
    }

    /// 查詢電台頻率與模式（供主畫面 LSB 提醒輪詢），不寫入也不操作 PTT。
    func readStatus(_ token: Progress) -> (hz: Int64, mode: Int, ok: Bool) {
        guard !token.isCancelled else { return (0, 0, false) }
        func query(_ host: String, _ port: String) -> (hz: Int64, mode: Int, ok: Bool) {
            var hz: Int64 = 0
            var mode: Int32 = 0
            let status = nbtv_cat_read_status(host, port, &hz, &mode)
            return (hz, Int(mode), Int(status) == NBTV_CAT_OK)
        }
        switch self {
        case let .rigctld(host, port):
            return query(host, port)
        case let .serial(model, port, baud):
            return (try? HamlibPTT.withCATPort(model: Int(model), port: port, baud: baud, cancellation: token) { tcp in
                token.isCancelled ? (0, 0, false) : query("127.0.0.1", String(tcp))
            }) ?? (0, 0, false)
        }
    }

    func perform(previous: nbtv_cat_state?, hz: Int64, mode: Int) -> CATReply {
        func run(_ host: String, _ port: String, _ id: Int32) -> CATReply {
            var state = nbtv_cat_state()
            nbtv_cat_run(host, port, id, previous?.receiver ?? 0, hz, Int32(mode), &state)
            let reason: String
            switch Int(state.status) {
            case NBTV_CAT_OK:
                return CATReply(state: state, message: hz > 0 || mode != 0 ? L("電台已確認設定。") : nil)
            case NBTV_CAT_UNSUPPORTED: reason = L("電台不支援這項操作。")
            case NBTV_CAT_MISMATCH: reason = L("電台或 Slice 已變更，請重新讀取。")
            case NBTV_CAT_UNCONFIRMED:
                reason = state.receiver != 0 ? L("無法確認變更。請檢查 SmartSDR 的調頻權限，再重新讀取電台。")
                                             : L("無法確認電台是否已套用設定，請重新讀取。")
            case NBTV_CAT_TRANSMITTING: reason = L("電台正在發射，無法調整。")
            default: reason = L("電台未回覆，請檢查 CAT 連線。")
            }
            return CATReply(state: nil, message: reason)
        }
        switch self {
        case let .rigctld(host, port):
            return run(host, port, previous?.model ?? 0)
        case let .serial(model, port, baud):
            do {
                return try HamlibPTT.withCATPort(model: Int(model), port: port, baud: baud) { tcp in
                    run("127.0.0.1", String(tcp), model)
                }
            } catch {
                return CATReply(state: nil, message: error.localizedDescription)
            }
        }
    }
}

struct CATReply {
    let state: nbtv_cat_state?
    let message: String?
}

struct CATButton: View {
    @EnvironmentObject var model: AppModel
    @State private var showing = false

    var body: some View {
        Button { showing.toggle() } label: {
            Text("CAT").font(Theme.ui(12, .semibold))
                .foregroundColor(model.catBusy || showing ? Theme.rx : Theme.secondary)
                .padding(.horizontal, 10)
                .frame(height: 32)
                .background(RoundedRectangle(cornerRadius: 6).fill(Theme.button))
                .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .accessibilityLabel(L("CAT 電台控制"))
        .help(L("CAT 電台控制"))
        .popover(isPresented: $showing, arrowEdge: .bottom) {
            let target = CATTarget(model.settings)
            CATPanel(target: target).id(target).environmentObject(model)
        }
    }
}

struct CATPanel: View {
    @EnvironmentObject var model: AppModel
    @Environment(\.openWindow) private var openWindow
    @Environment(\.dismiss) private var dismiss
    let target: CATTarget?
    @State private var reply: CATReply?
    @State private var frequency = ""

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack {
                VStack(alignment: .leading, spacing: 3) {
                    Text(L("CAT 電台控制")).font(Theme.ui(14, .semibold))
                    Text(model.settings.pttSummary)
                        .font(Theme.ui(12)).foregroundColor(Theme.secondary)
                        .lineLimit(1).truncationMode(.middle)
                }
                Spacer()
                if let target {
                    Button(L("讀取電台")) { model.runCAT(target, completion: update) }
                        .buttonStyle(SmallButtonStyle(enabled: model.canControlCAT))
                        .disabled(!model.canControlCAT)
                } else {
                    Button(L("設定…")) {
                        dismiss()
                        openWindow(id: "settings")
                    }
                    .buttonStyle(SmallButtonStyle())
                }
            }
            Rectangle().fill(Theme.separator).frame(height: 1)
            if let target, let state = reply?.state {
                controls(target, state)
            }
            if model.catBusy {
                note(L("正在與電台通訊…"), Theme.rx)
            } else if target == nil {
                note(L("請在「PTT 控制」中完成 CAT 連線設定。"))
            } else if !model.canControlCAT {
                note(L("請在接收時操作，並先關閉定時發射。"), Theme.tx)
            } else if let message = reply?.message {
                note(message, reply?.state == nil ? Theme.tx : Theme.rx)
            } else if reply == nil {
                note(L("請先讀取電台，再調整頻率或模式。"))
            }
            note(L("短波數據模式請使用 USB-D／DATA-U。"))
        }
        .padding(16)
        .frame(width: 370)
        .font(Theme.ui(13))
        .foregroundColor(Theme.text)
        .background(Theme.menu)
        .environment(\.colorScheme, .dark)
        .onChange(of: model.canControlCAT, initial: true) { _, ready in
            // 若重開面板時上一筆操作尚未完成，等它結束再讀。失敗也有 reply，不會自動重試。
            guard ready, reply == nil, let target else { return }
            model.runCAT(target, completion: update)
        }
    }

    @ViewBuilder private func controls(_ target: CATTarget, _ state: nbtv_cat_state) -> some View {
        let modes = CATTarget.modes.filter { Int(state.modes) & $0 != 0 }
        let hz = nbtv_cat_parse_khz(frequency)
        if state.receiver != 0, let slice = UnicodeScalar(Int(state.receiver)) {
            note("SmartSDR · Slice \(slice)")
        }
        HStack {
            Text(state.hz > 0 ? CATTarget.kHz(state.hz) + " kHz" : "—")
                .font(Theme.mono(18, .semibold)).foregroundColor(Theme.rx)
            Spacer()
            Text(CATTarget.title(Int(state.mode))).font(Theme.mono(14, .semibold))
            if state.width > 0 {
                Text("\(state.width) Hz").font(Theme.mono(12)).foregroundColor(Theme.secondary)
            }
        }
        if state.can_set_freq != 0 {
            VStack(alignment: .leading, spacing: 5) {
                note(L("電台頻率（kHz）"))
                HStack {
                    let enabled = model.canControlCAT && hz > 0 && hz != state.hz
                    let submit = {
                        let entered = nbtv_cat_parse_khz(frequency)
                        guard entered > 0, entered != state.hz else { return }
                        model.runCAT(target, previous: state, hz: entered, completion: update)
                    }
                    TextField("", text: $frequency)
                        .textFieldStyle(.plain)
                        .onSubmit(submit)
                        .font(Theme.mono(14))
                        .padding(.horizontal, 10)
                        .frame(height: 28)
                        .background(RoundedRectangle(cornerRadius: 6).fill(Theme.well))
                        .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(Theme.buttonRing, lineWidth: 1))
                        .accessibilityLabel(L("電台頻率（kHz）"))
                        .disabled(!model.canControlCAT)
                    Button(L("設定頻率"), action: submit)
                        .buttonStyle(SmallButtonStyle(enabled: enabled)).disabled(!enabled)
                }
                if hz == 0 { note(L("請輸入有效的 kHz 頻率，最多三位小數。"), Theme.tx) }
            }
        }
        if !modes.isEmpty {
            VStack(alignment: .leading, spacing: 5) {
                note(L("模式"))
                // 只標示電台已確認的模式，不讓讀回結果再觸發一次切換。
                let selection = Binding(
                    get: { Int(state.mode) },
                    set: { mode in
                        guard model.canControlCAT, mode != Int(state.mode) else { return }
                        model.runCAT(target, previous: state, mode: mode, completion: update)
                    })
                SegmentedControl(options: modes.map { (value: $0, title: CATTarget.title($0)) },
                                 selection: selection, horizontalPadding: 4)
                    .disabled(!model.canControlCAT)
                    .accessibilityLabel(L("模式"))
            }
        } else if state.can_set_freq == 0 {
            note(L("只能讀取"))
        }
    }

    private func note(_ text: String, _ color: Color = Theme.secondary) -> some View {
        Text(text).font(Theme.ui(12)).foregroundColor(color).fixedSize(horizontal: false, vertical: true)
    }

    private func update(_ result: CATReply) {
        reply = result
        frequency = CATTarget.kHz(result.state?.hz ?? 0)
    }
}
