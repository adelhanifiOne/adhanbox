// Contours d'un texte (latin ou arabe), mis en forme par CoreText : les
// lettres arabes prennent leurs formes liées (debut, milieu, fin), ce que
// fontTools seul ne fait pas. Sortie JSON : liste de contours [[x, y], ...]
// en points typographiques, y vers le haut, ordre visuel gauche -> droite.
// Usage : swift texte_contours.swift <police.ttf> "<texte>"
import Foundation
import CoreText
import CoreGraphics

let args = CommandLine.arguments
guard args.count >= 3 else { FileHandle.standardError.write("usage: police texte\n".data(using: .utf8)!); exit(2) }
let url = URL(fileURLWithPath: args[1]) as CFURL
guard let descs = CTFontManagerCreateFontDescriptorsFromURL(url) as? [CTFontDescriptor], let d = descs.first else { exit(3) }
let font = CTFontCreateWithFontDescriptor(d, 100, nil)
let attr = NSAttributedString(string: args[2], attributes: [NSAttributedString.Key(kCTFontAttributeName as String): font])
let line = CTLineCreateWithAttributedString(attr)
var contours: [[[Double]]] = []
var cur: [[Double]] = []
func ferme() { if cur.count > 2 { contours.append(cur) }; cur = [] }
for run in (CTLineGetGlyphRuns(line) as! [CTRun]) {
    let n = CTRunGetGlyphCount(run)
    var glyphs = [CGGlyph](repeating: 0, count: n)
    var pos = [CGPoint](repeating: .zero, count: n)
    CTRunGetGlyphs(run, CFRange(location: 0, length: n), &glyphs)
    CTRunGetPositions(run, CFRange(location: 0, length: n), &pos)
    let runFont = (CTRunGetAttributes(run) as NSDictionary)[kCTFontAttributeName as String] as! CTFont
    for i in 0..<n {
        var t = CGAffineTransform(translationX: pos[i].x, y: pos[i].y)
        guard let path = CTFontCreatePathForGlyph(runFont, glyphs[i], &t) else { continue }
        var last = CGPoint.zero
        path.applyWithBlock { el in
            let e = el.pointee
            switch e.type {
            case .moveToPoint: ferme(); last = e.points[0]; cur.append([Double(last.x), Double(last.y)])
            case .addLineToPoint: last = e.points[0]; cur.append([Double(last.x), Double(last.y)])
            case .addQuadCurveToPoint:
                let a = e.points[0], b = e.points[1]
                for k in 1...8 { let t = CGFloat(k) / 8, u = 1 - t
                    cur.append([Double(u*u*last.x + 2*u*t*a.x + t*t*b.x), Double(u*u*last.y + 2*u*t*a.y + t*t*b.y)]) }
                last = b
            case .addCurveToPoint:
                let a = e.points[0], b = e.points[1], c = e.points[2]
                for k in 1...12 { let t = CGFloat(k) / 12, u = 1 - t
                    let x = u*u*u*last.x + 3*u*u*t*a.x + 3*u*t*t*b.x + t*t*t*c.x
                    let y = u*u*u*last.y + 3*u*u*t*a.y + 3*u*t*t*b.y + t*t*t*c.y
                    cur.append([Double(x), Double(y)]) }
                last = c
            case .closeSubpath: ferme()
            @unknown default: break
            }
        }
        ferme()
    }
}
let data = try! JSONSerialization.data(withJSONObject: contours)
FileHandle.standardOutput.write(data)
