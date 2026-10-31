import CoreGraphics

let options: CGWindowListOption = [.optionOnScreenOnly, .excludeDesktopElements]
if let windows = CGWindowListCopyWindowInfo(options, kCGNullWindowID) as? [[String: Any]] {
    for window in windows {
        let owner = window[kCGWindowOwnerName as String] as? String ?? ""
        guard owner == "shtsm-native" else { continue }
        if CommandLine.arguments.count > 1 {
            let pid = window[kCGWindowOwnerPID as String] as? Int ?? -1
            guard String(pid) == CommandLine.arguments[1] else { continue }
        }
        guard (window[kCGWindowLayer as String] as? Int ?? -1) == 0 else { continue }
        if let number = window[kCGWindowNumber as String] as? UInt32 {
            print(number)
            break
        }
    }
}
