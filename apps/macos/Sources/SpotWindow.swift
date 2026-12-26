// qso.freedv.org 的唯讀連線和公開通報有各自的生命週期。只有開著 Spots 才接收清單。
import AppKit
import CNBTV
import Combine
import SwiftUI

enum SpotIndicator {
    case idle, rx, related, tx

    init(_ row: nbtv_spot) {
        if row.transmitting != 0 { self = .tx }
        else if row.receiving == 0 { self = .idle }
        else { self = row.related != 0 ? .related : .rx }
    }

    func voiceSNR(_ db: Double?) -> String {
        guard self == .rx || self == .related, let db else { return "—" }
        return String(format: db == db.rounded() ? "%.0f" : "%.1f", db)
    }
}

struct SpotLocal: Equatable {
    let transmitting: Bool
    let hz: Int64
    let callsign: String
}

private struct StationSpot: Identifiable, Equatable {
    let id: UInt64
    let callsign: String
    let grid: String
    let hz: Int64
    let indicator: SpotIndicator
    let snrDB: Double?
    let message: String
}

private final class SpotFeed: ObservableObject {
    @Published private(set) var rows: [StationSpot] = []
    @Published private(set) var status = NBTV_REPORTER_OFF
    private var viewer: OpaquePointer?
    private let demo = ProcessInfo.processInfo.environment["NBTV_DEBUG_SPOTS"] == "demo" &&
        ProcessInfo.processInfo.environment["NBTV_DEBUG_SCRIPT"] != nil

    func open(_ local: SpotLocal) {
        guard Voice.available else { return }
        if demo {
            status = NBTV_REPORTER_ONLINE
            rows = [
                StationSpot(id: 1, callsign: "N0CALL", grid: "FN31AB", hz: 7_140_125, indicator: .tx, snrDB: nil, message: "CQ NBeeTV 📻"),
                StationSpot(id: 2, callsign: "N0CALL/P", grid: "PL05", hz: 14_236_000, indicator: .idle, snrDB: nil, message: ""),
                StationSpot(id: 3, callsign: "N1CALL", grid: "FN32", hz: 7_140_125, indicator: .related, snrDB: 8, message: ""),
                StationSpot(id: 4, callsign: "N2CALL", grid: "FN30", hz: 21_340_000, indicator: .rx, snrDB: -3, message: ""),
            ]
            return
        }
        if viewer == nil { viewer = nbtv_spots_create() }
        if let viewer { nbtv_spots_set_open(viewer, 1) }
        refresh(local)
    }

    func close() {
        if let viewer { nbtv_spots_set_open(viewer, 0) }
        rows = []
        status = NBTV_REPORTER_OFF
    }

    deinit {
        if let viewer { nbtv_spots_destroy(viewer) }
    }

    func refresh(_ local: SpotLocal) {
        guard let viewer else { return }
        nbtv_spots_set_local(viewer, local.transmitting ? 1 : 0, local.hz, local.callsign)
        var items: UnsafePointer<nbtv_spot>?
        var count: Int32 = 0
        let next = Int(nbtv_spots_snapshot(viewer, &items, &count))
        // C 快照中的字串只保證有效到下次 refresh。雙擊時使用畫面當時的識別碼和頻率。
        let snapshot = UnsafeBufferPointer(start: items, count: Int(count)).map { item in
            StationSpot(id: item.id, callsign: String(cString: item.callsign), grid: String(cString: item.grid),
                        hz: item.hz, indicator: SpotIndicator(item), snrDB: item.has_snr != 0 ? item.snr_db : nil,
                        message: String(cString: item.message))
        }
        if next != status { status = next }
        if rows != snapshot { rows = snapshot }
    }

    func current(_ spot: StationSpot, target: CATTarget) -> Bool {
        guard status == NBTV_REPORTER_ONLINE else { return false }
        if demo {
            // 示範資料只可調整本機模擬的 rigctld。
            guard case .rigctld("127.0.0.1", _) = target else { return false }
            return rows.contains(spot)
        }
        guard let viewer else { return false }
        return nbtv_spots_current(viewer, spot.id, spot.hz) != 0
    }
}

extension AppModel {
    var spotLocal: SpotLocal {
        SpotLocal(transmitting: isOnAir, hz: nbtv_cat_parse_khz(reporterFrequency), callsign: settings.callsign)
    }

    /// 重用 CAT 面板的能力檢查、PTT 互鎖及寫入後讀回。第一次查詢期間對方可能已轉台或離線。
    func tuneSpot(hz: Int64, current: @escaping (CATTarget) -> Bool, completion: @escaping (CATReply) -> Void) {
        guard canControlCAT, let target = CATTarget(settings) else { return }
        let stale = CATReply(state: nil, message: L("電台狀態已變更，請重新選擇。"))
        guard hz > 0, current(target) else { return completion(stale) }
        runCAT(target) { [weak self] read in
            guard let self, self.canControlCAT, current(target) else { return completion(stale) }
            guard let state = read.state else { return completion(read) }
            guard state.can_set_freq != 0 else {
                return completion(CATReply(state: nil, message: L("電台不支援這項操作。")))
            }
            if state.hz == hz {
                return completion(CATReply(state: state, message: L("電台已確認設定。")))
            }
            self.runCAT(target, previous: state, hz: hz, completion: completion)
        }
    }
}

struct SpotWindow: View {
    static let headerHeight: CGFloat = 46
    @EnvironmentObject private var model: AppModel
    @StateObject private var feed = SpotFeed()
    @State private var hovered: UInt64?
    @State private var reply: CATReply?

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 8) {
                Color.clear.frame(width: TitlebarMetrics.buttonsWidth)
                Text("NBeeTV Spots").font(Theme.ui(14, .semibold))
                if feed.status == NBTV_REPORTER_ONLINE {
                    Text("\(feed.rows.count)").font(Theme.mono(12, .semibold)).foregroundColor(Theme.rx)
                }
                Spacer()
                Circle().fill(feed.status == NBTV_REPORTER_ONLINE ? Theme.rx : Theme.tertiary).frame(width: 7, height: 7)
                Text("qso.freedv.org").font(Theme.ui(12)).foregroundColor(Theme.secondary)
            }
            .padding(.horizontal, 16)
            .frame(height: Self.headerHeight)
            .background(Theme.bar)
            columns(nil).background(Theme.panel)
            if feed.rows.isEmpty {
                Text(emptyNote).foregroundColor(Theme.secondary).frame(maxWidth: .infinity, maxHeight: .infinity)
            } else {
                ScrollView {
                    LazyVStack(spacing: 0) {
                        ForEach(feed.rows) { spot in
                            let enabled = spot.hz > 0 && model.canControlCAT && CATTarget(model.settings) != nil
                            columns(spot)
                                .background(hovered == spot.id && enabled ? Theme.rxPill : Theme.background)
                                .contentShape(Rectangle())
                                .onHover { over in hovered = over ? spot.id : nil }
                                .onTapGesture(count: 2) {
                                    guard enabled else { return }
                                    reply = nil
                                    model.tuneSpot(hz: spot.hz, current: { feed.current(spot, target: $0) }) { reply = $0 }
                                }
                                .id("\(spot.id):\(spot.hz)") // 兩下之間若已轉台，第二下不能操作新的頻率。
                        }
                    }
                }
            }
            footer
                .font(Theme.ui(12))
                .foregroundColor(Theme.secondary)
                .padding(.horizontal, 16)
                .frame(maxWidth: .infinity, minHeight: 38, alignment: .leading)
                .background(Theme.bar)
        }
        .font(Theme.ui(13))
        .foregroundColor(Theme.text)
        .background(Theme.background)
        // 主畫面頻繁刷新時仍用同一個工作輪詢，視窗關閉後 SwiftUI 會取消它。
        .task {
            guard !Task.isCancelled else { return }
            model.spotsOpen = true
            feed.open(model.spotLocal)
            while !Task.isCancelled {
                do { try await Task.sleep(for: .milliseconds(500)) } catch { return }
                feed.refresh(model.spotLocal)
            }
        }
        // 發射開始、結束和調頻時立刻更新，不必等下一次輪詢。
        .onChange(of: model.spotLocal) { _, local in feed.refresh(local) }
        .onChange(of: CATTarget(model.settings)) { _, _ in reply = nil }
        .onDisappear { model.spotsOpen = false; feed.close(); reply = nil }
    }

    private var emptyNote: String {
        switch feed.status {
        case NBTV_REPORTER_ONLINE: return L("目前沒有使用 NBeeTV 的電台。")
        case NBTV_REPORTER_RETRY: return L("連線失敗，稍後重試")
        case NBTV_REPORTER_REFUSED: return L("伺服器拒絕連線，請重新開啟 Spots。")
        default: return L("正在連線到 FreeDV Reporter…")
        }
    }

    static func qrzURL(for callsign: String) -> URL? {
        let trimmed = callsign.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        guard !trimmed.isEmpty,
              !trimmed.hasPrefix("/"),
              !trimmed.hasSuffix("/"),
              !trimmed.contains("//") else { return nil }
        // 僅允許標準業餘無線電呼號字元，保留可攜呼號的斜線（QRZ 使用 /db/CALL/P 路徑），避免注入非預期 URL 結構。
        let allowed = CharacterSet(charactersIn: "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/-")
        guard trimmed.unicodeScalars.allSatisfy({ allowed.contains($0) }) else { return nil }
        return URL(string: "https://www.qrz.com/db/\(trimmed)")
    }

    static var openExternalURL: (URL) -> Void = { NSWorkspace.shared.open($0) }

    static func openQRZ(for callsign: String) -> Bool {
        guard let url = qrzURL(for: callsign) else { return false }
        openExternalURL(url)
        return true
    }

    private func columns(_ spot: StationSpot?) -> some View {
        let label = Theme.ui(12, .semibold)
        return HStack(spacing: 12) {
            Group {
                if let spot {
                    Text(verbatim: spot.callsign)
                        .font(Theme.mono(13, .semibold))
                        .frame(width: 126, height: 38, alignment: .leading)
                        .contentShape(Rectangle())
                        .overlay {
                            RightClickOverlay {
                                _ = SpotWindow.openQRZ(for: spot.callsign)
                            }
                        }
                        .help(L("右鍵點擊呼號可直接開啟 QRZ.com"))
                } else {
                    Text(verbatim: L("呼號"))
                        .font(label)
                        .frame(width: 126, alignment: .leading)
                }
            }
            Text(verbatim: spot?.grid ?? L("網格"))
                .font(spot == nil ? label : Theme.mono(12))
                .frame(width: 78, alignment: .leading)
            Text(verbatim: spot.map { $0.hz > 0 ? CATTarget.kHz($0.hz) : "—" } ?? L("頻率（kHz）"))
                .font(spot == nil ? label : Theme.mono(13, .semibold))
                .frame(width: 120, alignment: .trailing)
            Group {
                if let spot {
                    indicator(spot.indicator)
                } else {
                    Text(L("狀態")).font(label)
                }
            }
            .frame(width: 62)
            Text(verbatim: spot.map { $0.indicator.voiceSNR($0.snrDB) } ?? L("語音 SNR（dB）"))
                .font(spot == nil ? label : Theme.mono(13, .semibold))
                .frame(width: 108)
            Text(verbatim: spot.map { $0.message.isEmpty ? "—" : $0.message } ?? L("訊息"))
                .font(spot == nil ? label : Theme.ui(13))
                .frame(maxWidth: .infinity, alignment: .leading)
                .help(Text(verbatim: spot?.message ?? ""))
        }
        .lineLimit(1)
        .foregroundColor(spot == nil ? Theme.secondary : Theme.text)
        .padding(.horizontal, 16)
        .frame(height: spot == nil ? 32 : 38)
        .overlay(alignment: .bottom) { Rectangle().fill(Theme.separator).frame(height: 1) }
    }

    @ViewBuilder private func indicator(_ state: SpotIndicator) -> some View {
        switch state {
        case .idle, .related:
            let note = state == .related ? L("同頻電台在本台發射期間回報收訊（最近 5 秒）") : L("無近期收訊回報")
            Circle().fill(state == .related ? Color(hex: 0x44D675) : Theme.tertiary)
                .frame(width: 10, height: 10)
                .accessibilityLabel(Text(note))
                .help(Text(note))
        case .tx, .rx:
            let color = state == .tx ? Theme.tx : Theme.rx
            Text(state == .tx ? "TX" : "RX").font(Theme.mono(12, .bold))
                .foregroundColor(color)
                .padding(.horizontal, 9).padding(.vertical, 3)
                .background(Capsule().fill(color.opacity(0.12)))
        }
    }

    @ViewBuilder private var footer: some View {
        if !model.settings.pttMode.usesCAT {
            Text(L("未啟用 CAT，僅供查看。"))
        } else if CATTarget(model.settings) == nil {
            Text(L("請在「PTT 控制」中完成 CAT 連線設定。"))
        } else if model.catBusy {
            Text(L("正在與電台通訊…")).foregroundColor(Theme.rx)
        } else if !model.canControlCAT {
            Text(L("請在接收時操作，並先關閉定時發射。")).foregroundColor(Theme.tx)
        } else if let reply, let message = reply.message {
            if let state = reply.state {
                Text(message + "  " + CATTarget.kHz(state.hz) + " kHz").foregroundColor(Theme.rx)
            } else {
                Text(message).foregroundColor(Theme.tx)
            }
        } else {
            Text(L("連按兩下電台可用 CAT 切換頻率；右鍵點擊呼號可開啟 QRZ.com。"))
        }
    }
}

/// 攔截右鍵點擊並直接觸發動作，同時讓左鍵（含連按兩下）與游標懸停事件正常穿透給底下的 SwiftUI 視圖。
private struct RightClickOverlay: NSViewRepresentable {
    let onRightClick: () -> Void

    func makeNSView(context: Context) -> RightClickCatcherView {
        let view = RightClickCatcherView()
        view.onRightClick = onRightClick
        return view
    }

    func updateNSView(_ nsView: RightClickCatcherView, context: Context) {
        nsView.onRightClick = onRightClick
    }
}

private final class RightClickCatcherView: NSView {
    var onRightClick: (() -> Void)?

    override func hitTest(_ point: NSPoint) -> NSView? {
        guard let event = NSApp.currentEvent else { return nil }
        // 只接右鍵（含 macOS Control+左鍵）；一般左鍵單擊／雙擊與游標移動直接交還底層列，避免干擾連按兩下 CAT 調頻。
        switch event.type {
        case .rightMouseDown, .rightMouseUp:
            return bounds.contains(convert(point, from: superview)) ? self : nil
        case .leftMouseDown where event.modifierFlags.contains(.control):
            return bounds.contains(convert(point, from: superview)) ? self : nil
        default:
            return nil
        }
    }

    override func mouseDown(with event: NSEvent) {
        if event.modifierFlags.contains(.control) {
            onRightClick?()
        } else {
            super.mouseDown(with: event)
        }
    }

    override func rightMouseDown(with event: NSEvent) {
        onRightClick?()
    }
}
