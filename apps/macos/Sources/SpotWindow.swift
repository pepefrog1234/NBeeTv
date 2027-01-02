// 兩個唯讀清單與本台的公開通報各自獨立，只有視窗開著時才連線。
import AppKit
import CNBTV
import Combine
import SwiftUI

enum SpotSource: String, CaseIterable {
    case nbeeTV = "spots", hamDV = "hamdv"

    var buttonTitle: String { self == .hamDV ? "HamDV" : "Spots" }
    var domain: String { self == .hamDV ? "hamdv.rfcake.com" : "qso.freedv.org" }
    var title: String { self == .hamDV ? L("HamDV 公開回報") : "NBeeTV Spots" }
}

enum SpotIndicator {
    case idle, rx, related, tx

    init(_ row: nbtv_spot) {
        if row.transmitting != 0 { self = .tx }
        else if row.receiving == 0 { self = .idle }
        else { self = row.related != 0 ? .related : .rx }
    }

    func voiceSNR(_ db: Double?, includeLast: Bool = false) -> String {
        guard includeLast || self == .rx || self == .related, let db, db.isFinite else { return "—" }
        return String(format: db == db.rounded() ? "%.0f" : "%.1f", db)
    }
}

struct SpotLocal: Equatable {
    let transmitting: Bool
    let hz: Int64
    let callsign: String
}

struct StationSpot: Identifiable, Equatable {
    let id: UInt64
    let callsign: String
    let grid: String
    let hz: Int64
    let indicator: SpotIndicator
    let snrDB: Double?
    let message: String
    var mode = ""
    var heard = ""
}

/// 雙擊的兩下必須落在同一列、同一個連線識別碼與頻率，且操作同一台電台。
/// 收訊狀態、SNR 或訊息刷新不會中斷操作。
struct SpotSelection: Hashable {
    let index: Int
    let id: UInt64
    let hz: Int64
    let target: CATTarget?

    init(_ spot: StationSpot, index: Int, target: CATTarget?) {
        self.index = index
        id = spot.id
        hz = spot.hz
        self.target = target
    }
}

extension StationSpot {
    /// C 字串只在下次快照前有效。立即複製，尤其不可讓雙擊操作引用更新後的頻率。
    init(_ item: nbtv_spot) {
        func copy(_ value: UnsafePointer<CChar>?) -> String { value.map { String(cString: $0) } ?? "" }
        self.init(id: item.id, callsign: copy(item.callsign), grid: copy(item.grid), hz: item.hz,
                  indicator: SpotIndicator(item), snrDB: item.has_snr != 0 ? item.snr_db : nil,
                  message: copy(item.message), mode: copy(item.mode), heard: copy(item.heard))
    }
}

final class SpotFeed: ObservableObject {
    let source: SpotSource
    @Published private(set) var rows: [StationSpot] = []
    @Published private(set) var status = NBTV_REPORTER_OFF
    private var viewer: OpaquePointer?
    private let demo: Bool

    init(source: SpotSource, demo: Bool = false) {
        self.source = source
        let environment = ProcessInfo.processInfo.environment
        self.demo = demo || (environment["NBTV_DEBUG_SPOTS"] == "demo" && environment["NBTV_DEBUG_SCRIPT"] != nil)
    }

    func open(_ local: SpotLocal) {
        guard Voice.available else { return }
        if demo {
            status = NBTV_REPORTER_ONLINE
            if source == .hamDV {
                rows = [
                    StationSpot(id: 1, callsign: "N0CALL", grid: "FN31AB", hz: 7_140_125, indicator: .tx, snrDB: nil,
                                message: "CQ", mode: "NORA V2"),
                    StationSpot(id: 2, callsign: "N1CALL", grid: "FN32", hz: 7_140_125, indicator: .rx, snrDB: 0,
                                message: "", mode: "NORA V2", heard: "N0CALL"),
                    StationSpot(id: 3, callsign: "N2CALL", grid: "FN30", hz: 21_340_000, indicator: .idle, snrDB: -3,
                                message: "", mode: "Mondrian", heard: "N3CALL"),
                    StationSpot(id: 4, callsign: "N3CALL", grid: "FN35", hz: 14_236_000, indicator: .idle, snrDB: nil,
                                message: "", mode: "RADE V1"),
                ]
                return
            }
            rows = [
                StationSpot(id: 1, callsign: "N0CALL", grid: "FN31AB", hz: 7_140_125, indicator: .tx, snrDB: nil, message: "CQ NBeeTV 📻"),
                StationSpot(id: 2, callsign: "N0CALL/P", grid: "PL05", hz: 14_236_000, indicator: .idle, snrDB: nil, message: ""),
                StationSpot(id: 3, callsign: "N1CALL", grid: "FN32", hz: 7_140_125, indicator: .related, snrDB: 8, message: ""),
                StationSpot(id: 4, callsign: "N2CALL", grid: "FN30", hz: 21_340_000, indicator: .rx, snrDB: -3, message: ""),
            ]
            return
        }
        if viewer == nil { viewer = source == .hamDV ? nbtv_hamdv_spots_create() : nbtv_spots_create() }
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
        let snapshot = UnsafeBufferPointer(start: items, count: Int(count)).map(StationSpot.init)
        if next != status { status = next }
        if rows != snapshot { rows = snapshot }
    }

    func current(_ selection: SpotSelection, target: CATTarget) -> Bool {
        guard status == NBTV_REPORTER_ONLINE, selection.target == target, selection.hz > 0,
              rows.indices.contains(selection.index) else { return false }
        let spot = rows[selection.index]
        guard spot.id == selection.id, spot.hz == selection.hz else { return false }
        if demo {
            // 示範資料只可調整本機模擬的 rigctld。
            guard case .rigctld("127.0.0.1", _) = target else { return false }
            return true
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
    func tuneSpot(_ selection: SpotSelection, in feed: SpotFeed, completion: @escaping (CATReply) -> Void) {
        guard canTuneSpot, let target = CATTarget(settings) else { return }
        let stale = CATReply(state: nil, message: L("電台狀態已變更，請重新選擇。"))
        guard feed.current(selection, target: target) else { return completion(stale) }
        runCAT(target) { [weak self] read in
            guard let self, self.canTuneSpot, feed.current(selection, target: target) else { return completion(stale) }
            guard let state = read.state else { return completion(read) }
            guard state.can_set_freq != 0 else {
                return completion(CATReply(state: nil, message: L("電台不支援這項操作。")))
            }
            if state.hz == selection.hz {
                return completion(CATReply(state: state, message: L("電台已確認設定。")))
            }
            self.runCAT(target, previous: state, hz: selection.hz, completion: completion)
        }
    }
}

struct SpotWindow: View {
    static let headerHeight: CGFloat = 46
    @EnvironmentObject private var model: AppModel
    @StateObject private var feed: SpotFeed
    @State private var hovered: UInt64?
    @State private var reply: CATReply?
    private var source: SpotSource { feed.source }

    init(feed: @autoclosure @escaping () -> SpotFeed) {
        _feed = StateObject(wrappedValue: feed())
    }

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 8) {
                Color.clear.frame(width: TitlebarMetrics.buttonsWidth)
                Text(source.title).font(Theme.ui(14, .semibold))
                if feed.status == NBTV_REPORTER_ONLINE {
                    Text("\(feed.rows.count)").font(Theme.mono(12, .semibold)).foregroundColor(Theme.rx)
                }
                Spacer()
                Circle().fill(feed.status == NBTV_REPORTER_ONLINE ? Theme.rx : Theme.tertiary).frame(width: 7, height: 7)
                Text(source.domain).font(Theme.ui(12)).foregroundColor(Theme.secondary)
                if source == .hamDV {
                    Link(destination: URL(string: "https://hamdv.rfcake.com/")!) {
                        Label(L("開啟 HamDV 地圖"), systemImage: "arrow.up.right.square")
                            .font(Theme.ui(12, .semibold))
                            .foregroundColor(Theme.rx)
                    }
                    .padding(.leading, 8)
                }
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
                        let target = model.canTuneSpot ? CATTarget(model.settings) : nil
                        ForEach(Array(feed.rows.enumerated()), id: \.element.id) { index, spot in
                            let selection = SpotSelection(spot, index: index, target: target)
                            let enabled = spot.hz > 0 && target != nil && feed.status == NBTV_REPORTER_ONLINE
                            columns(spot)
                                .background(hovered == spot.id && enabled ? Theme.rxPill : Theme.background)
                                .contentShape(Rectangle())
                                .onHover { over in hovered = over ? spot.id : nil }
                                .onTapGesture(count: 2) {
                                    guard enabled else { return }
                                    reply = nil
                                    model.tuneSpot(selection, in: feed) { reply = $0 }
                                }
                                .id(selection)
                        }
                    }
                }
            }
            VStack(alignment: .leading, spacing: 4) {
                footer
                if source == .hamDV {
                    Text(L("RX 表示最近 5 秒有收訊，呼號與 SNR 顯示最近 5 分鐘內的最後一次收訊。"))
                }
            }
            .font(Theme.ui(12))
            .foregroundColor(Theme.secondary)
            .fixedSize(horizontal: false, vertical: true)
            .padding(.horizontal, 16)
            .padding(.vertical, 6)
            .frame(maxWidth: .infinity, minHeight: 38, alignment: .leading)
            .background(Theme.bar)
        }
        .font(Theme.ui(13))
        .foregroundColor(Theme.text)
        .background(Theme.background)
        // 主畫面頻繁刷新時仍用同一個工作輪詢，視窗關閉後 SwiftUI 會取消它。
        .task {
            guard !Task.isCancelled else { return }
            model.openSpotSources.insert(source)
            feed.open(model.spotLocal)
            while !Task.isCancelled {
                do { try await Task.sleep(for: .milliseconds(500)) } catch { return }
                feed.refresh(model.spotLocal)
            }
        }
        // 發射開始、結束和調頻時立刻更新，不必等下一次輪詢。
        .onChange(of: model.spotLocal) { _, local in feed.refresh(local) }
        .onChange(of: CATTarget(model.settings)) { _, _ in reply = nil }
        .onDisappear {
            model.openSpotSources.remove(source)
            feed.close()
            reply = nil
        }
    }

    private var emptyNote: String {
        switch feed.status {
        case NBTV_REPORTER_ONLINE: return source == .hamDV ? L("目前沒有 HamDV 電台回報。") : L("目前沒有使用 NBeeTV 的電台。")
        case NBTV_REPORTER_RETRY: return L("連線失敗，稍後重試")
        case NBTV_REPORTER_REFUSED: return source == .hamDV ? L("伺服器拒絕連線，請重新開啟 HamDV。") : L("伺服器拒絕連線，請重新開啟 Spots。")
        default: return source == .hamDV ? L("正在連線到 HamDV…") : L("正在連線到 FreeDV Reporter…")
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

    @ViewBuilder private func callsign(_ value: String?, title: String, width: CGFloat) -> some View {
        if let value, !value.isEmpty {
            Text(verbatim: value)
                .font(Theme.mono(13, .semibold))
                .minimumScaleFactor(0.8)
                .frame(width: width, height: 38, alignment: .leading)
                .contentShape(Rectangle())
                .overlay {
                    RightClickOverlay { _ = SpotWindow.openQRZ(for: value) }
                }
                .help(value + " · " + L("右鍵點擊呼號可直接開啟 QRZ.com"))
        } else {
            Text(verbatim: value == nil ? title : "—")
                .font(Theme.ui(12, .semibold))
                .frame(width: width, alignment: .leading)
        }
    }

    private func columns(_ spot: StationSpot?) -> some View {
        let label = Theme.ui(12, .semibold)
        let hamDV = source == .hamDV
        return HStack(spacing: hamDV ? 8 : 12) {
            callsign(spot?.callsign, title: L("呼號"), width: hamDV ? 118 : 126)
            Text(verbatim: spot.map { $0.grid.isEmpty ? "—" : $0.grid } ?? L("網格"))
                .font(spot == nil ? label : Theme.mono(12))
                .frame(width: hamDV ? 64 : 78, alignment: .leading)
            Text(verbatim: spot.map { $0.hz > 0 ? CATTarget.kHz($0.hz) : "—" } ?? L("頻率（kHz）"))
                .font(spot == nil ? label : Theme.mono(13, .semibold))
                .frame(width: hamDV ? 112 : 120, alignment: .trailing)
            if hamDV {
                Text(verbatim: spot.map { $0.mode.isEmpty ? "—" : $0.mode } ?? L("模式"))
                    .font(spot == nil ? label : Theme.ui(13, .semibold))
                    .frame(width: 110, alignment: .leading)
                    .padding(.leading, 6)
                    .help(Text(verbatim: spot?.mode ?? ""))
            }
            Group {
                if let spot {
                    indicator(spot.indicator)
                } else {
                    Text(L("狀態")).font(label)
                }
            }
            .frame(width: 62)
            if hamDV {
                callsign(spot?.heard, title: L("收到的呼號"), width: 110)
            }
            Text(verbatim: spot.map { $0.indicator.voiceSNR($0.snrDB, includeLast: hamDV) } ?? (hamDV ? "SNR (dB)" : L("語音 SNR（dB）")))
                .font(spot == nil ? label : Theme.mono(13, .semibold))
                .frame(width: hamDV ? 82 : 108)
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
        case .idle where source == .hamDV:
            Text(L("待機")).font(Theme.ui(12)).foregroundColor(Theme.secondary)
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
        } else if !model.canTuneSpot {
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
