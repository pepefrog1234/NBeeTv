// 畫布：疊在送出畫面上的一層字（例如「CQ BX4ACP」），發射前印在每一張畫面上。
// 字帶的樣子只跟文字、位置與畫面的大小有關，所以先在透明底上算好一張圖層，之後每一張畫面疊上去就好。
// 排版一律照 96×72 來算（下面的字級、留白都是這個大小上的像素）；畫面是 192×144 的模式整個放大兩倍，
// 字帶佔畫面的比例相同，字的筆畫細一倍。
import CoreGraphics
import CoreText
import Foundation

enum CanvasPosition: String {
    case top, bottom
}

/// 畫布的內容：印什麼字、印在畫面的上緣還是下緣。
struct CanvasStyle: Equatable {
    var text: String
    var position: CanvasPosition
}

/// 算好的圖層。建立之後不會再改，可以在任何佇列上使用。
final class CanvasLayer {
    let style: CanvasStyle
    /// 圖片上實際印出的各行文字
    let lines: [String]
    /// 這一層是給多大的畫面用的
    let size: PictureSize
    /// 字的大小（點；96×72 的畫面上一點就是一個像素，192×144 的是兩個）
    let fontSize: CGFloat
    /// 字帶佔畫面的哪幾列（從上往下數；這個大小的畫面上的列）
    let rows: Range<Int>
    private let pixels: [UInt8]   // 和畫面一樣大的 RGBA，顏色已經乘過透明度；字帶以外是全透明

    /// 字級與留白均以 96×72 的畫面座標量度。
    static let maximumFontSize: CGFloat = 18
    static let minimumFontSize: CGFloat = 9
    /// 單行字低於這個大小就換行
    static let wrapBelowFontSize: CGFloat = 12
    static let sideMargin: CGFloat = 3
    private static let padding: CGFloat = 3       // 字帶上下的留白
    private static let lineGap: CGFloat = 2
    private static let bandOpacity: CGFloat = 0.62
    static let maximumCharacters = 40

    /// size 是畫面的大小（預設 96×72）。沒有字可以印時回傳 nil。
    init?(style: CanvasStyle, size picture: PictureSize = .standard) {
        let text = String(style.text.trimmingCharacters(in: .whitespacesAndNewlines).prefix(CanvasLayer.maximumCharacters))
        guard !text.isEmpty else { return nil }
        // 排版用的座標是 96×72；實際的像素是它的 times 倍
        let width = NBTV.imageWidth, height = NBTV.imageHeight
        let times = picture.scale
        guard picture.width == width * times, picture.height == height * times else { return nil }
        let pixelWidth = picture.width, pixelHeight = picture.height
        let available = CGFloat(width) - 2 * CanvasLayer.sideMargin

        // 短字串維持原有的單行字級。長字串先換行，整個字帶太高時才再縮小。
        var fontSize = CanvasLayer.maximumFontSize
        var font = CanvasLayer.font(fontSize)
        while fontSize > CanvasLayer.wrapBelowFontSize && CanvasLayer.ink(text, font: font).width > available {
            fontSize -= 0.5
            font = CanvasLayer.font(fontSize)
        }
        var chosen = [String]()
        var typeset = [CTLine]()
        var inks = [CGRect]()
        var inkHeight: CGFloat = 0
        while true {
            chosen = CanvasLayer.wrap(text, width: available, font: font)
            guard !chosen.isEmpty else { return nil }
            typeset = chosen.map { CanvasLayer.line($0, font: font) }
            inks = typeset.map { CTLineGetBoundsWithOptions($0, .useGlyphPathBounds) }
            inkHeight = inks.reduce(0) { $0 + ceil($1.height) } + CGFloat(inks.count - 1) * CanvasLayer.lineGap
            if inkHeight + 2 * CanvasLayer.padding <= CGFloat(height) || fontSize <= CanvasLayer.minimumFontSize { break }
            fontSize -= 0.5
            font = CanvasLayer.font(fontSize)
        }
        let band = min(CGFloat(height), ceil(inkHeight + 2 * CanvasLayer.padding))

        // 3. 畫在透明的底上。CoreGraphics 的 y 軸朝上；記憶體裡的第一列是畫面的最上面那一列。
        var pixels = [UInt8](repeating: 0, count: pixelWidth * pixelHeight * 4)
        let drawn: Bool = pixels.withUnsafeMutableBytes { raw in
            guard let space = CGColorSpace(name: CGColorSpace.sRGB),
                  let context = CGContext(data: raw.baseAddress, width: pixelWidth, height: pixelHeight, bitsPerComponent: 8,
                                          bytesPerRow: pixelWidth * 4, space: space,
                                          bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return false }
            context.scaleBy(x: CGFloat(times), y: CGFloat(times))   // 之後都用 96×72 的座標畫
            let bandBottom = style.position == .top ? CGFloat(height) - band : 0
            context.setFillColor(CGColor(red: 0, green: 0, blue: 0, alpha: CanvasLayer.bandOpacity))
            context.fill(CGRect(x: 0, y: bandBottom, width: CGFloat(width), height: band))
            context.setShouldAntialias(true)
            context.setShouldSmoothFonts(false)   // 不要螢幕用的次像素彩邊
            context.setFillColor(CGColor(red: 1, green: 1, blue: 1, alpha: 1))
            var top = bandBottom + band - (band - inkHeight) / 2   // 第一行有墨範圍的上緣
            for (line, ink) in zip(typeset, inks) {
                // 基線放在整數的像素上，橫的筆畫才不會糊成兩列
                let baseline = (top - ink.maxY).rounded()
                let x = ((CGFloat(width) - ink.width) / 2 - ink.minX).rounded()
                context.textPosition = CGPoint(x: x, y: baseline)
                CTLineDraw(line, context)
                top -= ceil(ink.height) + CanvasLayer.lineGap
            }
            return true
        }
        guard drawn else { return nil }
        self.style = style
        self.size = picture
        self.lines = chosen
        self.fontSize = fontSize
        self.pixels = pixels
        let bandRows = Int(band) * times
        rows = style.position == .top ? 0..<bandRows : (pixelHeight - bandRows)..<pixelHeight
    }

    /// 疊到一張畫面上（RGB，每個像素三個位元組；要是這一層的大小），回傳疊好的畫面。大小不對時原樣回傳。
    func apply(to rgb: Data) -> Data {
        guard rgb.count == size.rgbBytes else { return rgb }
        var out = rgb
        let width = size.width
        out.withUnsafeMutableBytes { raw in
            let dst = raw.bindMemory(to: UInt8.self)
            for index in (rows.lowerBound * width)..<(rows.upperBound * width) {
                let alpha = Int(pixels[4 * index + 3])
                if alpha == 0 { continue }
                for channel in 0..<3 {
                    let under = (Int(dst[3 * index + channel]) * (255 - alpha) + 127) / 255
                    dst[3 * index + channel] = UInt8(min(255, under + Int(pixels[4 * index + channel])))
                }
            }
        }
        return out
    }

    // MARK: 排字

    private static func font(_ size: CGFloat) -> CTFont {
        CTFontCreateUIFontForLanguage(.emphasizedSystem, size, nil) ?? CTFontCreateWithName("Helvetica-Bold" as CFString, size, nil)
    }

    private static func line(_ text: String, font: CTFont) -> CTLine {
        let attributes: [CFString: Any] = [kCTFontAttributeName: font, kCTForegroundColorFromContextAttributeName: true]
        return CTLineCreateWithAttributedString(CFAttributedStringCreate(nil, text as CFString, attributes as CFDictionary))
    }

    private static func ink(_ text: String, font: CTFont) -> CGRect {
        CTLineGetBoundsWithOptions(line(text, font: font), .useGlyphPathBounds)
    }

    /// 優先在詞間空白換行；無空白的中文字或連續呼號則依實際字寬逐字換行。
    private static func wrap(_ text: String, width: CGFloat, font: CTFont) -> [String] {
        var lines = [String]()
        for paragraph in text.split(whereSeparator: { $0.isNewline }) {
            var rest = paragraph.drop(while: { $0.isWhitespace })
            while !rest.isEmpty {
                var end = rest.startIndex
                var lastSpace: String.Index?
                while end < rest.endIndex {
                    let next = rest.index(after: end)
                    if ink(String(rest[..<next]), font: font).width > width && end > rest.startIndex { break }
                    if rest[end].isWhitespace { lastSpace = end }
                    end = next
                }
                let cut = end < rest.endIndex ? (lastSpace ?? end) : end
                lines.append(String(rest[..<cut]).trimmingCharacters(in: .whitespaces))
                rest = rest[cut...].drop(while: { $0.isWhitespace })
            }
        }
        return lines
    }
}
