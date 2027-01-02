// 核心 C API（nbtv.h）的 Swift 包裝。這裡的物件都不是執行緒安全的：
// 同一個物件只能在同一條佇列上使用，由呼叫端（RadioEngine、AppModel）負責。
import CNBTV
import CoreGraphics
import Foundation

/// 畫面的大小（像素）。由模式決定：模式 3 與 11–14 是 96×72，模式 4–7 與 15（給 FM 用的大畫面）是 192×144，短波 HQ 模式 9、10 是 288×216。
struct PictureSize: Hashable {
    let width: Int
    let height: Int

    /// 一張畫面的位元組數（8 位元 RGB）
    var rgbBytes: Int { width * height * 3 }
    /// 「192×144」
    var text: String { "\(width)×\(height)" }
    /// 相對於標準大小放大幾倍：96×72 是 1，192×144 是 2。畫布的字、內附的測試圖照這個倍數放大。
    var scale: Int { max(1, width / PictureSize.standard.width) }

    /// 模式 11–14 的畫面
    static let standard = PictureSize(width: NBTV.imageWidth, height: NBTV.imageHeight)
}

enum NBTV {
    static let imageWidth = 96                           // 標準的畫面大小（模式 3 與 11–14）
    static let imageHeight = 72
    static let rgbBytes = imageWidth * imageHeight * 3   // 20736
    static let spectrumBins = 257                        // 0–3000 Hz
    static let spectrumMaxHz = 3000.0
    static let sampleRate = 48000                        // 外殼與核心之間一律用 48 kHz
    static let bandLowHz = 352.0                         // 訊號頻帶
    static let bandHighHz = 2648.0

    static var version: String { String(cString: nbtv_version_string()) }

    /// 畫面的編解碼（類神經網路的推論）最多同時用幾條執行緒。核心預設是邏輯處理器數、最多 8 條；0 回到預設，1 是完全不分工。
    /// 整個行程一起生效。app 平常不改它，自我測試用它模擬核心少的電腦。
    static func setInferenceThreads(_ count: Int) { nbtv_set_inference_threads(Int32(count)) }
    static var inferenceThreads: Int { Int(nbtv_inference_threads()) }

    /// 把輸入整理成可以傳送的呼號（轉大寫、去掉不能用的字元、最多 9 個字元）。
    static func normalizeCallsign(_ text: String) -> String {
        var buffer = [CChar](repeating: 0, count: 16)
        _ = nbtv_callsign_normalize(text, &buffer)
        return String(cString: buffer)
    }

    /// 核心的模式表裡有哪幾種畫面大小（96×72、192×144 與 288×216）。各種大小的位元組數都不一樣，
    /// 所以一張 RGB 的畫面由長度就看得出是哪一種：app 裡的畫面都是一段 Data，不另外帶寬高。
    static let pictureSizes: [PictureSize] = {
        var sizes = [PictureSize.standard]
        var info = nbtv_mode_info()
        for index in 0..<nbtv_mode_count() where nbtv_mode_at(index, &info) == 0 {
            let size = PictureSize(width: Int(info.image_width), height: Int(info.image_height))
            if !sizes.contains(size) { sizes.append(size) }
        }
        return sizes
    }()

    /// 這段 RGB 是多大的畫面；長度不是任何一種模式的畫面時回傳 nil。
    static func pictureSize(ofRGB rgb: Data) -> PictureSize? { pictureSizes.first { $0.rgbBytes == rgb.count } }

    /// RGB（寬×高×3）→ CGImage。大小由長度看出來（見 pictureSize(ofRGB:)）。
    static func image(fromRGB rgb: Data) -> CGImage? {
        guard let size = pictureSize(ofRGB: rgb), let provider = CGDataProvider(data: rgb as CFData),
              let space = CGColorSpace(name: CGColorSpace.sRGB) else { return nil }
        return CGImage(width: size.width, height: size.height, bitsPerComponent: 8, bitsPerPixel: 24, bytesPerRow: size.width * 3,
                       space: space, bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.none.rawValue), provider: provider,
                       decode: nil, shouldInterpolate: false, intent: .defaultIntent)
    }
}

/// 影像模型世代（新舊模型過渡期）：
/// 過渡期預設發射沿用舊版權重以相容現有軟體，同時接收端會自動辨識並解碼新舊兩套模型；
/// 使用者隨時可切換為新版無版權模型，舊版模型未來將被取代移除。
enum ModelGeneration: String, CaseIterable {
    case legacy
    case cleanRoom = "clean-room"

    var title: String {
        switch self {
        case .legacy: return L("舊版模型")
        case .cleanRoom: return L("新版模型")
        }
    }
}

/// 各個模式用的模型（畫面的編解碼是類神經網路）：每個模式各一份權重，放在 app 的 Resources 裡，第一次用到時載入
/// （小的約 0.1 秒，加寬的約 0.35 秒），之後所有的發射機、接收機共用；核心載入之後不會再改動它們，所以可以同時在不同的佇列上使用。
enum LearnedModel {
    /// 舊版權重檔（不含副檔名），過渡期預設發射與向下相容接收使用（模式 2 為全新無版權四相位漸進模式，兩代共用 261228-3）。
    static let singleGroupNames = [8: "261202-1", 9: "261202-2", 10: "261202-3"]
    static let resourceNames = ["261228-3", "261123-1", "261122-3", "261122-4", "261123-4", "261125-3", "261126-2", "261126-1", "261126-4", "261126-5", "261201-3", "261201-2", "261201-1"] + singleGroupNames.values.sorted()

    /// 新版無版權（Clean-Room）權重檔（含 261226-20..28 無彩色零色度正交修正定稿與模式 2 261228-3，可同時註冊給接收端）。
    static let cleanSingleGroupNames = [8: "261226-21", 9: "261226-22", 10: "261226-20"]
    static let cleanResourceNames = ["261228-3", "261226-16", "261226-23", "261226-14", "261226-25", "261226-7", "261226-8", "261226-9", "261226-28", "261226-27", "261226-4", "261226-18", "261226-3"] + cleanSingleGroupNames.values.sorted()

    private static func loadResources(_ names: [String]) -> [(name: String, handle: OpaquePointer)] {
        names.compactMap { name in
            guard let url = Bundle.main.url(forResource: name, withExtension: "bin"),
                  let data = try? Data(contentsOf: url, options: .mappedIfSafe),
                  let handle = data.withUnsafeBytes({ nbtv_model_load($0.bindMemory(to: UInt8.self).baseAddress, $0.count) }) else { return nil }
            return (name, handle)
        }
    }

    static let legacyLoaded: [(name: String, handle: OpaquePointer)] = loadResources(resourceNames)
    static let cleanLoaded: [(name: String, handle: OpaquePointer)] = loadResources(cleanResourceNames)
    /// 全部載入成功的模型（先載入新版、再載入不重複的舊版，讓接收端兩代皆可依標頭自動解碼，無標頭時退回舊版預設）。
    static let allLoaded: [(name: String, handle: OpaquePointer)] = {
        let seen = Set(cleanLoaded.map(\.name))
        return cleanLoaded + legacyLoaded.filter { !seen.contains($0.name) }
    }()
    /// 向下相容別名：舊版載入清單。
    static let loaded: [(name: String, handle: OpaquePointer)] = legacyLoaded
    static let handles: [OpaquePointer] = legacyLoaded.map(\.handle)
    static let allHandles: [OpaquePointer] = allLoaded.map(\.handle)

    static func loaded(for generation: ModelGeneration) -> [(name: String, handle: OpaquePointer)] {
        switch generation {
        case .legacy: return legacyLoaded
        case .cleanRoom: return cleanLoaded
        }
    }

    static func handles(for generation: ModelGeneration) -> [OpaquePointer] {
        loaded(for: generation).map(\.handle)
    }

    static func singleGroupName(modeID: Int, generation: ModelGeneration = .legacy) -> String? {
        switch generation {
        case .legacy: return singleGroupNames[modeID]
        case .cleanRoom: return cleanSingleGroupNames[modeID]
        }
    }

    static let hasCleanRoomModels: Bool = !cleanLoaded.isEmpty
    static let legacyModelIDs: Set<UInt32> = Set(legacyLoaded.map { nbtv_model_id($0.handle) })
    static let cleanModelIDs: Set<UInt32> = Set(cleanLoaded.map { nbtv_model_id($0.handle) })
    static let namesByID = Dictionary(allLoaded.map { (nbtv_model_id($0.handle), $0.name) }, uniquingKeysWith: { first, _ in first })

    static func find(modeID: Int, singleGroup: Bool = false, generation: ModelGeneration = .legacy) -> (name: String, handle: OpaquePointer)? {
        let pool = loaded(for: generation)
        let singleName = singleGroupName(modeID: modeID, generation: generation)
        if singleGroup {
            return pool.first { $0.name == singleName && nbtv_model_supports_mode($0.handle, Int32(modeID)) != 0 }
        }
        return pool.first {
            $0.name != singleName && nbtv_model_supports_mode($0.handle, Int32(modeID)) != 0
        }
    }
    /// 載入成功的舊版各模型識別碼（順序同 legacyLoaded）
    static let ids: [UInt32] = handles.map { nbtv_model_id($0) }
    /// 全部載入成功的模型識別碼（含新舊兩代）
    static let allIDs: [UInt32] = allHandles.map { nbtv_model_id($0) }
    /// 那個模型的識別碼；沒有的話是 nil
    static func id(modeID: Int, generation: ModelGeneration = .legacy) -> UInt32? {
        find(modeID: modeID, generation: generation).map { nbtv_model_id($0.handle) }
    }
    /// 那個模型的權重檔識別碼；收發兩邊要相同才解得出畫面
    static func idText(modeID: Int, generation: ModelGeneration = .legacy) -> String? {
        id(modeID: modeID, generation: generation).map { String(format: "%08X", $0) }
    }

    /// 沒有雜訊時對方看到的畫面：把一張畫面的通道值（EncodedFrame.values）用那個模式的模型解回來。
    /// 和發射機編碼時順便給的預覽是同一個結果；分開來是為了放到別的佇列上做（見 ModeInfo.previewApart）。
    /// 模型載入之後不會被改動，所以可以和發射、接收同時進行。個數對不上、沒有那個模式的模型回傳 nil。
    static func preview(values: [Float], modeID: Int, generation: ModelGeneration = .legacy) -> Data? {
        guard let mode = Modes.find(modeID), values.count == mode.learnedValues,
              let model = find(modeID: modeID, generation: generation) else { return nil }
        var rgb = [UInt8](repeating: 0, count: mode.pictureSize.rgbBytes)
        guard nbtv_model_decode(model.handle, values, Int32(values.count), &rgb) == 0 else { return nil }
        return Data(rgb)
    }
}

/// 接收端「合併最近幾幀」用的權重（核心的 nbtv_merge）：解每一幀之前，畫面沒變的地方把前面幾幀收到的值合進來，
/// 訊號弱時畫面比較清楚也比較穩定。每個畫面模型各配一份，放在 app 的 Resources 裡；和模型一樣第一次用到時載入，
/// 之後所有的接收機共用。少了哪一份，用那個模型的模式就照原來的方式解（模式 15 的大畫面沒有這種權重）。
enum MergeWeights {
    /// 舊版合併權重（模式 11、12、13、14；模式 2 的 261228-3 內建結構 4 四相位漸進融合，不需外部合併檔）。
    static let resourceNames = ["261124-10", "261124-8", "261124-9", "261124-7"]
    /// 新版無版權（Clean-Room）合併權重（模式 11g、12g、13g、14g）。
    static let cleanResourceNames = ["261226-17", "261226-24", "261226-15", "261226-26"]

    private static func loadResources(_ names: [String]) -> [(name: String, handle: OpaquePointer)] {
        names.compactMap { name in
            guard let url = Bundle.main.url(forResource: name, withExtension: "bin"),
                  let data = try? Data(contentsOf: url, options: .mappedIfSafe),
                  let handle = data.withUnsafeBytes({ nbtv_merge_load($0.bindMemory(to: UInt8.self).baseAddress, $0.count) }) else { return nil }
            return (name, handle)
        }
    }

    static let loaded: [(name: String, handle: OpaquePointer)] = loadResources(resourceNames)
    static let cleanLoaded: [(name: String, handle: OpaquePointer)] = loadResources(cleanResourceNames)
    static let allLoaded: [(name: String, handle: OpaquePointer)] = {
        let seen = Set(cleanLoaded.map(\.name))
        return cleanLoaded + loaded.filter { !seen.contains($0.name) }
    }()
    static let handles: [OpaquePointer] = loaded.map(\.handle)
    static let allHandles: [OpaquePointer] = allLoaded.map(\.handle)

    /// 各份權重配的畫面模型的識別碼（舊版順序同 loaded）
    static let modelIDs: [UInt32] = handles.map { nbtv_merge_model_id($0) }
    static let allModelIDs: [UInt32] = allHandles.map { nbtv_merge_model_id($0) }
    /// 這個畫面模型（以識別碼表示）有沒有配合併用的權重（或模型本身內建結構 4 四相位漸進融合）
    static func covers(modelID: UInt32) -> Bool {
        if allModelIDs.contains(modelID) { return true }
        return LearnedModel.allHandles.contains { nbtv_model_id($0) == modelID && nbtv_model_has_progressive_merge($0) != 0 }
    }
}

enum ReceiveFamily {
    case shortwave
    case fm

    var code: Int32 { self == .fm ? NBTV_MODE_FAMILY_FM : NBTV_MODE_FAMILY_SHORTWAVE }
}

/// 一個傳輸模式，資料取自 nbtv_mode_at()。
struct ModeInfo: Identifiable, Hashable {
    let id: Int
    let frameSeconds: Double
    let frameSamples: Int
    let frameSymbols: Int
    let payloadSymbols: Int
    let learnedValues: Int  // 一張畫面變成幾個實數
    let learnedWidth: Int   // 模型第一層的通道數
    var pictureSize = PictureSize.standard   // 畫面的大小：96×72、192×144 或 288×216
    var scatteredPilots = true               // 酬載裡有沒有散佈導頻；沒有的是給 FM 用的幀（模式 3–7），同樣的時間多送 2 成的資料
    var modelName = ""      // 用的模型的名稱（訓練完成的年月日-當天第幾個），例如「261123-1」
    var largeModel = false  // 用的是加寬的大型網路（運算量約四倍）

    var adjustableGroups: Bool { id == 10 }
    var progressive: Bool { id == 8 || id == 9 || adjustableGroups }
    var fm: Bool { !progressive && (pilotFree || id == 15) }
    var receiveFamily: ReceiveFamily { fm ? .fm : .shortwave }
    func pictureSeconds(groups: Int) -> Double {
        Double(nbtv_mode_picture_samples(Int32(id), Int32(groups))) / Double(NBTV_DUPLEX_PICTURE_RATE)
    }

    func transmitGroups(hqGroups: Int, voice: VoiceLayout?, singleGroup: Bool) -> Int {
        if progressive, voice?.hfSplit == true, singleGroup { return 1 }
        return id == 8 ? 2 : id == 9 ? 4 : hqGroups
    }

    /// 畫面比標準的 96×72 大。
    var largePicture: Bool { pictureSize != .standard }

    /// 「模式 11」
    var name: String { L("模式 %d", id) }

    /// 幀裡沒有導頻（模式 3–7）。這種幀只能用在訊號穩定、沒有頻偏的 FM 語音通道。
    var pilotFree: Bool { !scatteredPilots }

    /// 「中等」；給 FM 用的模式是「FM 大畫面」，幀裡沒有導頻的（不管畫面大小）是「FM 無導頻」
    var detail: String { progressive ? L("短波 HQ") : pilotFree ? L("FM 無導頻") : (fm && largePicture) ? L("FM 大畫面") : Self.qualityName(payloadSymbols: payloadSymbols) }

    /// 模式選單裡那一列的說明。沒有導頻的幾個模式自成一組（標題已經說了是哪一種幀），這裡只寫畫面的細緻程度：
    /// 一張畫面送的值愈多愈細（模式 3、4 最少，是「快速」；模式 5 和模式 15 一樣多，是「標準」；模式 6 是「較細」；模式 7 是「細緻」）。
    var menuDetail: String {
        guard pilotFree else { return detail }
        return learnedValues <= 4000 ? L("快速") : learnedValues <= 8000 ? L("標準") : learnedValues <= 12000 ? L("較細") : L("細緻")
    }

    /// 發射時「對方看到的畫面」要不要另外解（不接在編碼後面）。編碼和預覽的解碼原本是一口氣做完的；
    /// 加寬的模型配上大畫面（模式 4）只用一條執行緒時編一張約 0.4 秒、解一張約 0.7 秒（M4 Max），接在一起比一幀還長。
    /// 核心會把推論分給幾條執行緒，快的電腦上不成問題（這台是 0.08 與 0.13 秒）；核心少、比較慢的電腦上發射就會接不上。
    /// 這裡用模型的大小估「只用一條執行緒」解一張的時間（一般的模型、96×72 約 0.054 秒；寬一倍或畫面大一倍各是四倍），
    /// 超過半幀就分開：編碼的那條佇列只做編碼，預覽晚一點才出來（見 AppModel 的 scheduleTransmitPreview）。
    var previewApart: Bool {
        let wide = Double(learnedWidth) / 32.0, large = Double(pictureSize.rgbBytes) / Double(PictureSize.standard.rgbBytes)
        return 0.054 * wide * wide * large > 0.5 * pictureSeconds(groups: 4)
    }

    /// 「模式 11 · 中等」
    var label: String { detail.isEmpty ? name : "\(name) · \(detail)" }

    /// 「2.72 秒」
    var secondsText: String { secondsText(groups: 11) }
    func secondsText(groups: Int, voice: VoiceLayout? = nil, singleGroup: Bool = false) -> String {
        let count = transmitGroups(hqGroups: groups, voice: voice, singleGroup: singleGroup)
        if let voice, voice.hfSplit, receiveFamily == .shortwave {
            return L("%.3f 秒", pictureSeconds(groups: count) * voice.slowFactor)
        }
        var seconds = pictureSeconds(groups: count)
        if let voice, voice.supports(self) { seconds *= voice.slowFactor }
        return L("%.2f 秒", seconds)
    }

    /// 「類神經網路」或「大型網路」；大畫面的模式是畫面的大小「192×144」
    var contentText: String { largePicture ? pictureSize.text : largeModel ? L("大型網路") : L("類神經網路") }

    func transmitModelName(voice: VoiceLayout?, singleGroup: Bool, generation: ModelGeneration = .legacy) -> String {
        let baseName = LearnedModel.find(modeID: id, generation: generation)?.name ?? modelName
        guard voice?.hfSplit == true else { return baseName }
        if singleGroup, let name = LearnedModel.singleGroupName(modeID: id, generation: generation) { return name }
        return baseName
    }

    /// 右側欄模式鈕下面的說明
    var summary: String { summary(groups: 11) }
    func summary(groups: Int, voice: VoiceLayout? = nil, singleGroup: Bool = false, generation: ModelGeneration = .legacy) -> String {
        let duration = secondsText(groups: groups, voice: voice, singleGroup: singleGroup)
        let activeModel = transmitModelName(voice: voice, singleGroup: singleGroup, generation: generation)
        if (voice?.hfSplit == true && progressive && singleGroup) || (!fm && largePicture && !progressive) {
            return L("每張 %@ · %@ · 模型 %@", duration, pictureSize.text, activeModel)
        }
        let text = id == 9 ? L("每張固定 %@ · %@，分四組逐步接收", duration, pictureSize.text)
            : progressive ? L("每張 %@ · %@，每收到一組就更新畫面", duration, pictureSize.text)
            : pilotFree && largePicture ? L("每張 %@ · %@ 的大畫面，幀裡沒有導頻，只給 FM 用，實驗中", duration, pictureSize.text)
            : pilotFree ? L("每張 %@ · 幀裡沒有導頻，只給 FM 用，實驗中", duration)
            : largePicture ? L("每張 %@ · %@ 的大畫面，給 FM 用，實驗中", duration, pictureSize.text)
            : largeModel ? L("每張 %@ · 大型的類神經網路編碼，實驗中", duration) : L("每張 %@ · 類神經網路編碼，實驗中", duration)
        return activeModel.isEmpty ? text : text + L(" · 模型 %@", activeModel)
    }

    /// 依每幀的酬載符號數取的名字：愈長的幀放得下愈多的值，畫面愈細，但每張也愈久。
    /// 目前的模式是 23（快速）、37（粗略）、100（中等）個符號。
    static func qualityName(payloadSymbols: Int) -> String {
        payloadSymbols < 30 ? L("快速") : payloadSymbols < 60 ? L("粗略") : payloadSymbols < 150 ? L("中等") : L("細緻")
    }
}

enum Modes {
    /// app 裡有模型的模式，依核心模式表的順序。少了哪一份權重檔，那個模式就不在裡面（選單不列、也不能發射）。
    static let all: [ModeInfo] = {
        var list: [ModeInfo] = []
        var info = nbtv_mode_info()
        for index in 0..<nbtv_mode_count() where nbtv_mode_at(index, &info) == 0 {
            let values = Int(info.learned_values), width = Int(info.learned_width)
            let picture = PictureSize(width: Int(info.image_width), height: Int(info.image_height))
            guard let model = LearnedModel.find(modeID: Int(info.id)) else { continue }
            list.append(ModeInfo(id: Int(info.id), frameSeconds: info.frame_seconds, frameSamples: Int(info.frame_samples),
                                 frameSymbols: Int(info.frame_symbols),
                                 payloadSymbols: Int(info.payload_symbols), learnedValues: values, learnedWidth: width,
                                 pictureSize: picture, scatteredPilots: info.scattered_pilots != 0,
                                 modelName: model.name))
        }
        // 模型比其他模式寬的標成「大型」（模式 13、14）
        let narrowest = list.map(\.learnedWidth).min() ?? 0
        for i in list.indices { list[i].largeModel = list[i].learnedWidth > narrowest }
        return list
    }()

    /// 選單的順序：依每幀的長短由快到慢；一樣長的，模型小的在前（模式編號是 14、12、11、13）。
    /// 給 FM 用的模式是另外一類，排在後面：畫面 96×72、沒有導頻的（3）；大畫面有導頻的（15）；
    /// 大畫面沒有導頻的（4、5、6、7，由快到慢）。選單裡各自成一組，見 ModeMenuView。
    static let menuOrder: [ModeInfo] = all.sorted {
        ($0.fm ? 1 : 0, $0.pictureSize.width, $0.pilotFree ? 1 : 0, $0.payloadSymbols, $0.learnedWidth, $0.id)
            < ($1.fm ? 1 : 0, $1.pictureSize.width, $1.pilotFree ? 1 : 0, $1.payloadSymbols, $1.learnedWidth, $1.id)
    }
    static func find(_ id: Int) -> ModeInfo? { all.first { $0.id == id } }
    /// 沒有選過（或原本選的模式已經不存在）時用的模式：模式 11；app 裡沒有它的模型的話，用手上有的第一個。
    static let defaultID: Int = find(11)?.id ?? all.first?.id ?? 11
}

enum ContactTag: Equatable {
    case cq, qsy(UInt64), seventyThree

    init?(wire: nbtv_contact_tag) {
        switch (wire.id, wire.frequency_hz) {
        case (NBTV_TAG_CQ, 0): self = .cq
        case (NBTV_TAG_QSY, let hz) where hz > 0: self = .qsy(hz)
        case (NBTV_TAG_73, 0): self = .seventyThree
        default: return nil
        }
    }

    var isQSY: Bool {
        if case .qsy = self { return true }
        return false
    }

    var wire: (id: Int32, hz: UInt64) {
        switch self {
        case .cq: return (NBTV_TAG_CQ, 0)
        case .qsy(let hz): return (NBTV_TAG_QSY, hz)
        case .seventyThree: return (NBTV_TAG_73, 0)
        }
    }

    /// Convert decimal kHz to integer Hz without rounding a floating-point value.
    static func qsy(kHz text: String) -> ContactTag? {
        let normalized = text.trimmingCharacters(in: .whitespacesAndNewlines).replacingOccurrences(of: ",", with: ".")
        let parts = normalized.components(separatedBy: ".")
        guard (1...2).contains(parts.count), parts.allSatisfy({ !$0.isEmpty && $0.utf8.allSatisfy { (48...57).contains($0) } }) else { return nil }
        let fraction = parts.count == 2 ? parts[1] : ""
        guard fraction.count <= 3, let hz = UInt64(parts[0] + fraction + String(repeating: "0", count: 3 - fraction.count)), hz > 0 else { return nil }
        return .qsy(hz)
    }

    var text: String {
        switch self {
        case .cq: return "CQ"
        case .seventyThree: return "73"
        case .qsy(let hz):
            let whole = String(hz / 1000)
            var fraction = String(format: "%03d", Int(hz % 1000))
            while fraction.last == "0" { fraction.removeLast() }
            return "QSY " + whole + (fraction.isEmpty ? "" : "." + fraction) + " kHz"
        }
    }
}

/// 接收機交出來的一幀。
struct DecodedFrame {
    struct HQIdentity {
        let receptionID: UInt64
        let pictureNumber: Int
        let callsign: String
    }
    let modeID: Int
    let decoded: Bool       // 有畫面
    let modelMissing: Bool  // 收到了一幀，但權重和對方的不同（或 app 裡沒有那個模式的權重檔），所以沒有畫面
    let headerOK: Bool
    let callsign: String
    var contactTag: ContactTag?
    let sequence: Int
    let snrDb: Double
    var offsetHz: Double
    var hqGroups = 0
    var hqReceived = 0
    var hqIdentity: HQIdentity? = nil
    var airtimeFactor = 1.0
    var decodedModelID: UInt32 = 0
    var startSample: Int64 = 0
    var pictureStartSample: Int64 = 0
    var airStart: Date?
    var rxSession: UUID?
    var receivedSpeech: ReceivedSpeechWindow?
    var radeV2SnrDb: Double?
    var noraV2SnrDb: Double?
    let rgb: Data?          // 有畫面時是「寬×高×3」：96×72，模式 4–7 與 15 是 192×144（見 NBTV.pictureSize(ofRGB:)）
}

final class CoreReceiver {
    private let handle: OpaquePointer
    private let frame: UnsafeMutablePointer<nbtv_rx_frame>

    init(sampleRate: Int = NBTV.sampleRate) {
        guard let h = nbtv_rx_create(Int32(sampleRate)), let f = nbtv_shim_frame_alloc() else { fatalError("無法建立接收機") }
        handle = h
        frame = f
        for model in LearnedModel.allHandles { nbtv_rx_set_model(handle, model) }
        for merge in MergeWeights.allHandles { nbtv_rx_set_merge(handle, merge) }
    }

    deinit {
        nbtv_rx_destroy(handle)
        nbtv_shim_frame_free(frame)
    }

    func reset() { nbtv_rx_reset(handle) }
    func setReceiveFamily(_ family: ReceiveFamily) { _ = nbtv_rx_set_mode_family(handle, family.code) }

    /// 語音＋畫面：打開之後收的是合成訊號裡的畫面（先分出畫面那一段、還原成原來的樣子才解），平常的訊號收不到；
    /// nil 關掉。切換時接收機回到初始狀態。
    @discardableResult
    func setDuplex(_ layout: VoiceLayout?) -> Bool {
        nbtv_rx_set_duplex(handle, layout?.code ?? NBTV_DUPLEX_OFF) == 0
    }

    /// 要不要把最近幾幀合起來解（預設不要）。只對有配合併用權重的模型有作用；重設不會改變這個設定。
    func setMerging(_ on: Bool) { nbtv_rx_set_merging(handle, on ? 1 : 0) }

    func push(_ samples: [Float]) {
        samples.withUnsafeBufferPointer { nbtv_rx_push(handle, $0.baseAddress, Int32($0.count)) }
    }

    /// 音訊到此為止（讀完一個錄音檔）：接收機留著、等下一幀的位置確定才交的那一幀，之後可以用 pollFrame 取出來。
    func finish() { nbtv_rx_finish(handle) }

    /// 搜尋短波及 FM 的導頻。
    func searchAllFamilies() { _ = nbtv_rx_set_mode_family(handle, NBTV_MODE_FAMILY_ALL) }

    func status() -> nbtv_rx_status {
        var s = nbtv_rx_status()
        nbtv_rx_get_status(handle, &s)
        return s
    }

    func pollFrame() -> DecodedFrame? {
        var hq = nbtv_hq_picture_id()
        var tag = nbtv_contact_tag()
        guard nbtv_rx_poll_frame_with_tag(handle, frame, &hq, &tag) == 1 else { return nil }
        // 畫面的大小跟著模式（核心填在這一幀裡）；緩衝區是照最大的畫面配的
        let bytes = Int(frame.pointee.image_width) * Int(frame.pointee.image_height) * 3
        let decoded = frame.pointee.decoded != 0 && bytes > 0 && bytes <= Int(nbtv_shim_frame_rgb_capacity())
        return DecodedFrame(
            modeID: Int(frame.pointee.mode_id),
            decoded: decoded,
            modelMissing: frame.pointee.model_missing != 0,
            headerOK: frame.pointee.header_ok != 0,
            callsign: String(cString: nbtv_shim_frame_callsign(frame)),
            contactTag: ContactTag(wire: tag),
            sequence: Int(frame.pointee.sequence),
            snrDb: Double(frame.pointee.snr_db),
            offsetHz: Double(frame.pointee.freq_offset_hz),
            hqGroups: Int(frame.pointee.hq_groups), hqReceived: Int(frame.pointee.hq_received),
            hqIdentity: hq.reception_id == 0 ? nil : .init(receptionID: hq.reception_id, pictureNumber: Int(hq.picture_number),
                                                           callsign: withUnsafePointer(to: &hq) { String(cString: nbtv_shim_hq_callsign($0)) }),
            decodedModelID: frame.pointee.decoded_model_id,
            startSample: frame.pointee.start_sample,
            pictureStartSample: frame.pointee.picture_start_sample,
            rgb: decoded ? Data(bytes: nbtv_shim_frame_rgb(frame), count: bytes) : nil)
    }
}

/// 發射端做好的一幀。
struct EncodedFrame {
    let contactTag: ContactTag?
    let samples: [Float]   // 48 kHz
    let preview: Data      // 沒有雜訊時對方看到的畫面，和送進去的那一張一樣大；預覽另外解的時候是空的
    let modeID: Int
    let sequence: Int
    var values: [Float] = []   // 預覽另外解的時候：這張畫面的通道值，交給 LearnedModel.preview(values:modeID:)
}

final class CoreTransmitter {
    private let handle: OpaquePointer
    private var activeGeneration: ModelGeneration = .legacy
    /// 目前這個模式的畫面大小：encode 只收這個大小的畫面
    private(set) var pictureSize = PictureSize.standard

    init(sampleRate: Int = NBTV.sampleRate, generation: ModelGeneration = .legacy) {
        guard let h = nbtv_tx_create(Int32(sampleRate)) else { fatalError("無法建立發射機") }
        handle = h
        activeGeneration = generation
        let models = LearnedModel.handles(for: generation)
        for model in (models.isEmpty ? LearnedModel.handles : models) { nbtv_tx_set_model(handle, model) }
    }

    deinit { nbtv_tx_destroy(handle) }

    func setModelGeneration(_ generation: ModelGeneration) {
        guard generation != activeGeneration else { return }
        let models = LearnedModel.handles(for: generation)
        guard !models.isEmpty else { return }
        nbtv_tx_set_model(handle, nil)
        for model in models { nbtv_tx_set_model(handle, model) }
        activeGeneration = generation
    }

    @discardableResult
    func setMode(_ id: Int) -> Bool {
        var info = nbtv_mode_info()
        guard nbtv_tx_set_mode(handle, Int32(id)) == 0, nbtv_mode_by_id(Int32(id), &info) == 0 else { return false }
        pictureSize = PictureSize(width: Int(info.image_width), height: Int(info.image_height))
        return true
    }
    @discardableResult
    func setHQGroups(_ groups: Int) -> Bool { nbtv_tx_set_hq_groups(handle, Int32(groups)) == 0 }

    @discardableResult
    func setPictureGroups(modeID: Int, groups: Int) -> Bool { nbtv_tx_set_picture_groups(handle, Int32(modeID), Int32(groups)) == 0 }

    func setCallsign(_ callsign: String) { nbtv_tx_set_callsign(handle, callsign) }
    /// 一幀最多有幾個取樣（語音＋畫面打開時，實際的個數可能少幾個）
    var frameSamples: Int { Int(nbtv_tx_frame_samples(handle)) }

    /// 語音＋畫面：打開之後給的是「畫面那一半」（放慢、搬到畫面的頻段、音量照比例調好），每一幀在空中的時間是原來的
    /// layout.slowFactor 倍；語音那一半另外做（VoiceSender），播放時加上去。nil 關掉。只能在兩次發射之間改（finish 之後）。
    /// 語音和畫面一樣大（0 dB，和 VoiceSender 用的核心預設值相同）；modeID 目前沒有用到。
    @discardableResult
    func setDuplex(_ layout: VoiceLayout?, modeID: Int) -> Bool {
        nbtv_tx_set_duplex(handle, layout?.code ?? NBTV_DUPLEX_OFF, 0) == 0
    }

    /// 把一張畫面做成一幀音訊。畫面要是目前這個模式的大小（pictureSize）。
    /// 失敗（大小不對、目前的模式沒有模型）回傳 nil。
    /// previewApart：不在這裡解預覽，改給這張畫面的通道值，之後由 LearnedModel.preview(values:modeID:) 在別的佇列上解
    /// （模型大、幀又短的模式用，見 ModeInfo.previewApart）。
    func encode(rgb: Data, previewApart: Bool = false, tag: ContactTag? = nil) -> EncodedFrame? {
        let wireTag = tag?.wire ?? (id: NBTV_TAG_NONE, hz: UInt64(0))
        guard rgb.count == pictureSize.rgbBytes, nbtv_tx_set_tag(handle, wireTag.id, wireTag.hz) == 0 else { return nil }
        let count = frameSamples
        var samples = [Float](repeating: 0, count: count)
        var info = nbtv_tx_frame_info()
        if previewApart {
            let written = rgb.withUnsafeBytes { src in
                nbtv_tx_encode_image(handle, src.bindMemory(to: UInt8.self).baseAddress, &samples, Int32(count), nil, &info)
            }
            guard written > 0, Int(written) <= count else { return nil }
            samples.removeLast(count - Int(written))
            var mode = nbtv_mode_info()
            guard nbtv_mode_by_id(info.mode_id, &mode) == 0 else { return nil }
            var values = [Float](repeating: 0, count: Int(mode.learned_values))
            guard nbtv_tx_last_values(handle, &values, Int32(values.count)) == Int32(values.count) else { return nil }
            return EncodedFrame(contactTag: tag, samples: samples, preview: Data(), modeID: Int(info.mode_id), sequence: Int(info.sequence), values: values)
        }
        var preview = [UInt8](repeating: 0, count: pictureSize.rgbBytes)
        let written = rgb.withUnsafeBytes { src in
            nbtv_tx_encode_image(handle, src.bindMemory(to: UInt8.self).baseAddress, &samples, Int32(count), &preview, &info)
        }
        guard written > 0, Int(written) <= count else { return nil }
        samples.removeLast(count - Int(written))
        return EncodedFrame(contactTag: tag, samples: samples, preview: Data(preview), modeID: Int(info.mode_id), sequence: Int(info.sequence))
    }

    /// 取消最近編好、但決定不送的那一幀：發射機回到編它之前的狀態（幀序號、重取樣濾波器）。
    /// 沒有可以取消的幀時回傳 false。
    @discardableResult
    func discardLast() -> Bool { nbtv_tx_discard_last(handle) == 0 }

    /// 發射結束時取出重取樣濾波器裡剩下的尾巴。
    func finish() -> [Float] {
        var tail = [Float](repeating: 0, count: max(256, Int(nbtv_tx_tail_samples(handle))))
        let n = nbtv_tx_finish(handle, &tail, Int32(tail.count))
        return Array(tail[0..<Int(max(n, 0))])
    }
}

final class CoreSpectrum {
    private let handle: OpaquePointer

    init(sampleRate: Int = NBTV.sampleRate) {
        guard let h = nbtv_spectrum_create(Int32(sampleRate)) else { fatalError("無法建立頻譜分析") }
        handle = h
    }

    deinit { nbtv_spectrum_destroy(handle) }

    func reset() { nbtv_spectrum_reset(handle) }

    func push(_ samples: [Float]) {
        samples.withUnsafeBufferPointer { nbtv_spectrum_push(handle, $0.baseAddress, Int32($0.count)) }
    }

    /// 取出一列頻譜（dBFS，257 點），沒有的話回傳 nil。
    func poll() -> [Float]? {
        var row = [Float](repeating: 0, count: NBTV.spectrumBins)
        return nbtv_spectrum_poll(handle, &row) == 1 ? row : nil
    }
}
