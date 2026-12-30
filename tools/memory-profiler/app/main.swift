import AppKit
import Darwin

signal(SIGPIPE, SIG_IGN)

let app = NSApplication.shared
app.setActivationPolicy(.regular)
let path = CommandLine.arguments.dropFirst().first { !$0.hasPrefix("-") }
let delegate = Profiler(launchURL: path.map { URL(fileURLWithPath: $0) })
app.delegate = delegate
app.run()
