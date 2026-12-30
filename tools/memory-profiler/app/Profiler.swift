import AppKit
import Darwin

private func textLabel(_ text: String, size: CGFloat = 13, weight: NSFont.Weight = .regular) -> NSTextField {
    let label = NSTextField(labelWithString: text)
    label.font = .systemFont(ofSize: size, weight: weight)
    label.textColor = Palette.text
    return label
}

private final class Swatch: NSView {
    private let color: NSColor
    private let striped: Bool
    init(color: NSColor, striped: Bool = false) {
        self.color = color
        self.striped = striped
        super.init(frame: NSRect(x: 0, y: 0, width: 20, height: 14))
        widthAnchor.constraint(equalToConstant: 20).isActive = true
        heightAnchor.constraint(equalToConstant: 14).isActive = true
    }

    required init?(coder: NSCoder) { fatalError("Unsupported coder") }

    override func draw(_ dirtyRect: NSRect) {
        let shape = NSBezierPath(roundedRect: bounds, xRadius: 2, yRadius: 2)
        color.setFill()
        shape.fill()
        if striped {
            shape.addClip()
            let lines = NSBezierPath()
            for x in stride(from: -12, through: 20, by: 5) {
                lines.move(to: CGPoint(x: x, y: 0))
                lines.line(to: CGPoint(x: x + 13, y: 14))
            }
            lines.lineWidth = 2
            Palette.background.setStroke()
            lines.stroke()
        }
    }
}

private final class Surface: NSView {
    var onLayout: (() -> Void)?
    override var isFlipped: Bool { true }

    override func draw(_ dirtyRect: NSRect) {
        Palette.background.setFill()
        dirtyRect.fill()
    }

    override func layout() {
        super.layout()
        onLayout?()
    }
}

final class Profiler: NSObject, NSApplicationDelegate, NSTableViewDataSource, NSTableViewDelegate {
    private var launchURL: URL?
    private let worker = DispatchQueue(label: "tinfold.replay", qos: .userInitiated)
    private let surface = Surface()
    private let map = MemoryMap()
    private let title = textLabel("Memory map", size: 30, weight: .bold)
    private let open = NSButton(title: "Open trace", target: nil, action: nil)
    private let fit = NSButton(title: "Fit memory map", target: nil, action: nil)
    private let eventList = NSButton(title: "Hide events", target: nil, action: nil)
    private let legend = NSStackView()
    private let playback = NSView()
    private let previous = NSButton()
    private let play = NSButton()
    private let next = NSButton()
    private let slider = NSSlider(value: 0, minValue: 0, maxValue: 1, target: nil, action: nil)
    private let counter = textLabel("Event 0 / 0")
    private let status = textLabel("")
    private let follow = NSButton(title: "Follow live", target: nil, action: nil)
    private let scroll = NSScrollView()
    private let table = NSTableView()
    private let arenaScroller = NSScroller()
    private var window: NSWindow?
    private var session: ReplayEngine?
    private var info: TraceInfo?
    private var following = false
    private var polling: Timer?
    private var pulling = false
    private var generation = 0
    private var wanted: FrameRequest?
    private var rendering = false
    private var layoutRows = 1
    private var selecting = false
    private var selected = 0
    private var frame = MemoryFrame()
    private var timer: Timer?
    private var keyMonitor: Any?
    private var rowOffset: CGFloat = 0
    private var eventsVisible = true

    init(launchURL: URL?) { self.launchURL = launchURL }

    func applicationDidFinishLaunching(_ notification: Notification) {
        configureViews()
        let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 1160, height: 650),
                              styleMask: [.titled, .closable, .resizable, .miniaturizable], backing: .buffered, defer: false)
        window.title = "Tinfold Memory Profiler"
        window.minSize = NSSize(width: 650, height: 474)
        window.appearance = NSAppearance(named: .darkAqua)
        window.backgroundColor = Palette.background
        window.contentView = surface
        window.acceptsMouseMovedEvents = true
        window.center()
        window.makeKeyAndOrderFront(nil)
        self.window = window
        NSApp.activate(ignoringOtherApps: true)
        keyMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
            guard let self, self.window?.isKeyWindow == true, event.modifierFlags.intersection(.deviceIndependentFlagsMask).isEmpty
            else { return event }
            switch event.keyCode {
            case 123: self.step(-1); return nil
            case 124: self.step(1); return nil
            case 49: self.togglePlayback(); return nil
            default: return event
            }
        }
        if let launchURL { load(launchURL) }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }

    func application(_ application: NSApplication, open urls: [URL]) {
        guard let url = urls.first else { return }
        if let window {
            window.makeKeyAndOrderFront(nil)
            load(url)
        } else {
            launchURL = url
        }
    }

    private func configureViews() {
        follow.target = self
        follow.action = #selector(toggleFollow)
        follow.bezelStyle = .rounded
        follow.isHidden = true
        follow.toolTip = "Jump to the latest event and follow the recording"
        open.toolTip = "Open a Tinfold memory trace"
        fit.toolTip = "Fit every mapped region in the window"
        eventList.toolTip = "Hide the event list to show more arena sites"
        arenaScroller.target = self
        arenaScroller.action = #selector(scrollArenaList)
        arenaScroller.scrollerStyle = .legacy
        arenaScroller.setAccessibilityLabel("Arena sites")
        arenaScroller.toolTip = "Scroll through arena sites. Heap stays pinned."
        arenaScroller.isHidden = true
        open.setAccessibilityLabel("Open trace")
        fit.setAccessibilityLabel("Fit memory map")
        open.target = self
        open.action = #selector(openTrace)
        open.image = NSImage(systemSymbolName: "folder", accessibilityDescription: nil)
        fit.target = self
        fit.action = #selector(fitMemoryMap)
        fit.image = NSImage(systemSymbolName: "viewfinder", accessibilityDescription: nil)
        eventList.target = self
        eventList.action = #selector(toggleEventList)
        eventList.bezelStyle = .rounded
        legend.orientation = .horizontal
        legend.spacing = 23
        for (label, color, hatch) in [("Live (heap allocation)", Palette.heap, false),
                                      ("Live (arena allocation)", Palette.arena, false),
                                      ("Freed history (previously allocated)", Palette.history, true)] {
            let key = NSStackView(views: [Swatch(color: color, striped: hatch), textLabel(label)])
            key.orientation = .horizontal
            key.spacing = 7
            legend.addArrangedSubview(key)
        }
        setupButton(previous, "backward.end.fill", "Previous event", #selector(previousEvent))
        setupButton(play, "play.fill", "Play", #selector(togglePlayback))
        setupButton(next, "forward.end.fill", "Next event", #selector(nextEvent))
        previous.toolTip = "Step back one event (Left Arrow)"
        next.toolTip = "Step forward one event (Right Arrow)"
        slider.target = self
        slider.action = #selector(scrub)
        slider.isContinuous = true
        slider.setAccessibilityLabel("Event position")
        counter.alignment = .right
        counter.font = .monospacedDigitSystemFont(ofSize: 13, weight: .regular)
        status.textColor = Palette.secondary
        for view in [title, open, fit, eventList, legend, map, arenaScroller, playback, scroll, status, follow] { surface.addSubview(view) }
        for view in [previous, play, next, slider, counter] { playback.addSubview(view) }
        for panel in [map, playback, scroll] {
            panel.wantsLayer = true
            panel.layer?.borderColor = Palette.line.cgColor
            panel.layer?.borderWidth = 1
            panel.layer?.cornerRadius = 6
            panel.layer?.masksToBounds = true
        }
        playback.layer?.backgroundColor = Palette.panel.cgColor
        configureTable()
        map.onScroll = { [weak self] in self?.scrollMap($0) }
        map.onInspect = { [weak self] query, complete in
            guard let self, let session = self.session else { complete(nil); return }
            self.worker.async {
                let detail = try? session.inspect(query)
                DispatchQueue.main.async { complete(detail) }
            }
        }
        map.onMagnify = { [weak self] in self?.zoom(by: 1 + $0.magnification) }
        surface.onLayout = { [weak self] in self?.layout() }
        updateControls()
    }

    private func configureTable() {
        table.target = self
        table.doubleAction = #selector(focusEventAddress)
        table.delegate = self
        table.dataSource = self
        table.backgroundColor = Palette.background
        table.gridColor = Palette.line
        table.gridStyleMask = [.solidHorizontalGridLineMask]
        table.intercellSpacing = NSSize(width: 4, height: 1)
        table.rowHeight = 24
        table.columnAutoresizingStyle = .uniformColumnAutoresizingStyle
        for (name, width) in [("EVENT", 80.0), ("OPERATION", 145.0), ("ARENA", 210.0),
                              ("ADDRESS", 190.0), ("SIZE", 145.0)] {
            let column = NSTableColumn(identifier: NSUserInterfaceItemIdentifier(name))
            column.title = name
            column.minWidth = 57
            column.width = width
            if name == "SIZE" { column.headerCell.alignment = .right }
            table.addTableColumn(column)
        }
        scroll.documentView = table
        scroll.hasVerticalScroller = true
        scroll.drawsBackground = true
        scroll.backgroundColor = Palette.background
    }

    private func setupButton(_ button: NSButton, _ icon: String, _ label: String, _ action: Selector) {
        button.target = self
        button.action = action
        button.image = NSImage(systemSymbolName: icon, accessibilityDescription: label)
        button.setAccessibilityLabel(label)
        button.toolTip = label
    }

    private func layout() {
        let width = surface.bounds.width
        let height = surface.bounds.height
        let margin: CGFloat = 14
        let available = width - 2 * margin
        title.frame = NSRect(x: margin + 4, y: 12, width: 235, height: 39)
        eventList.frame = NSRect(x: width - margin - 112, y: 15, width: 112, height: 30)
        fit.frame = NSRect(x: eventList.frame.minX - 112, y: 15, width: 100, height: 30)
        open.frame = NSRect(x: fit.frame.minX - 112, y: 15, width: 100, height: 30)
        legend.frame = NSRect(x: margin + 6, y: 60, width: available - 12, height: 21)
        let arenaCount = max(0, (info?.labels.count ?? 1) - 1)
        let mapTop: CGFloat = 93
        let mapHeader = MemoryMap.rulerHeight + MemoryMap.heapHeight
        let tableHeight: CGFloat = eventsVisible ? 126 : 0
        let tableReserve = eventsVisible ? tableHeight + 12 : 0
        let fixedHeight = mapTop + 10 + 46 + tableReserve + 32
        let mapHeight = max(mapHeader + MemoryMap.rowHeight, height - fixedHeight)
        let visible = min(arenaCount, Int((mapHeight - mapHeader) / MemoryMap.rowHeight))
        map.frame = NSRect(x: margin, y: mapTop, width: available, height: mapHeight)
        arenaScroller.frame = NSRect(x: map.frame.maxX - 15, y: map.frame.minY + mapHeader,
                                      width: 15, height: mapHeight - mapHeader)
        playback.frame = NSRect(x: margin, y: map.frame.maxY + 10, width: available, height: 46)
        for (index, button) in [previous, play, next].enumerated() {
            button.frame = NSRect(x: 9 + index * 47, y: 8, width: 41, height: 30)
        }
        slider.frame = NSRect(x: 157, y: 12, width: max(50, available - 335), height: 22)
        counter.frame = NSRect(x: available - 166, y: 14, width: 156, height: 18)
        let tableTop = playback.frame.maxY + 12
        scroll.frame = NSRect(x: margin, y: tableTop, width: available, height: tableHeight)
        let footerTop = eventsVisible ? scroll.frame.maxY : playback.frame.maxY
        status.frame = NSRect(x: margin + 3, y: footerTop + 7, width: available - 118, height: 18)
        follow.frame = NSRect(x: width - margin - 112, y: footerTop + 2, width: 112, height: 28)
        let newRows = max(1, visible)
        let newFirst = min(map.first, max(1, arenaCount - newRows + 1))
        if newRows != layoutRows || newFirst != map.first {
            layoutRows = newRows
            map.visibleArenaRows = newRows
            map.first = newFirst
            requestFrame()
        }
        updateArenaScroller()
    }

    private var maxFirstArena: Int { max(1, (info?.labels.count ?? 1) - layoutRows) }

    private func updateArenaScroller() {
        let count = max(1, map.labels.count - 1)
        let scrollable = maxFirstArena > 1
        map.showsArenaScroller = scrollable
        arenaScroller.isHidden = !scrollable
        arenaScroller.isEnabled = scrollable
        if scrollable {
            arenaScroller.knobProportion = CGFloat(layoutRows) / CGFloat(count)
            arenaScroller.doubleValue = Double(map.first - 1) / Double(maxFirstArena - 1)
        }
    }

    private func scrollToArena(_ index: Int) {
        let first = min(max(1, index), maxFirstArena)
        if first != map.first {
            map.first = first
            requestFrame()
        }
    }

    @objc private func scrollArenaList() {
        switch arenaScroller.hitPart {
        case .decrementLine: scrollToArena(map.first - 1)
        case .incrementLine: scrollToArena(map.first + 1)
        case .decrementPage: scrollToArena(map.first - layoutRows)
        case .incrementPage: scrollToArena(map.first + layoutRows)
        default: scrollToArena(1 + Int((arenaScroller.doubleValue * Double(maxFirstArena - 1)).rounded()))
        }
    }

    @objc private func toggleEventList() {
        eventsVisible.toggle()
        scroll.isHidden = !eventsVisible
        eventList.title = eventsVisible ? "Hide events" : "Show events"
        eventList.toolTip = eventsVisible ? "Hide the event list to show more arena sites" : "Show the event list at the current event"
        surface.needsLayout = true
    }

    @objc private func openTrace() {
        let panel = NSOpenPanel()
        panel.title = "Open memory trace"
        panel.allowsMultipleSelection = false
        panel.canChooseDirectories = false
        guard let window else { return }
        panel.beginSheetModal(for: window) { [weak self] response in
            if response == .OK, let url = panel.url { self?.load(url) }
        }
    }

    private func load(_ url: URL) {
        stopPlayback()
        generation += 1
        let opening = generation
        session = nil
        info = nil
        stopPolling()
        stopFollowing()
        pulling = false
        follow.isHidden = true
        rendering = false
        wanted = nil
        selected = 0
        frame = MemoryFrame()
        map.blocks = []
        map.displayedEvent = nil
        map.axis = AddressAxis()
        map.range = map.axis.extent
        map.labels = ["Heap"]
        map.tree = ArenaTree()
        map.first = 1
        map.plotMessage = "Reading trace…"
        status.stringValue = ""
        map.update()
        table.reloadData()
        updateControls()
        guard let engine = Bundle.main.url(forAuxiliaryExecutable: "tinfold-replay") else {
            showError("The Tinfold replay engine is missing from the app bundle.")
            return
        }
        worker.async { [weak self] in
            let result = Result { try ReplayEngine(executable: engine, trace: url) }
            DispatchQueue.main.async {
                guard let self, self.generation == opening else { return }
                switch result {
                case .failure(let error): self.showError(error.localizedDescription)
                case .success(let session):
                    self.session = session
                    let info = session.initialInfo
                    self.info = info
                    self.map.labels = info.labels
                    self.map.tree = info.tree
                    self.map.axis = info.axis
                    self.map.range = info.axis.extent
                    self.map.plotMessage = info.events == 0 ? "This trace contains no memory events." : ""
                    self.window?.representedURL = url
                    self.updateStatus(info)
                    self.select(info.complete ? (info.events + 1) / 2 : info.events)
                    self.surface.needsLayout = true
                }
            }
        }
    }

    private func showError(_ message: String) {
        stopPlayback()
        stopPolling()
        stopFollowing()
        session = nil
        info = nil
        selected = 0
        map.blocks = []
        map.displayedEvent = nil
        map.plotMessage = message
        map.update()
        status.stringValue = message
        updateControls()
    }

    @objc private func fitMemoryMap() {
        if let info {
            map.range = info.axis.extent
            requestFrame()
        }
    }

    @objc private func previousEvent() { step(-1) }
    @objc private func nextEvent() { step(1) }

    private func step(_ delta: Int) {
        stopPlayback()
        stopFollowing()
        select(selected + delta)
    }

    @objc private func scrub() {
        stopPlayback()
        stopFollowing()
        select(slider.integerValue)
    }

    @objc private func togglePlayback() {
        if timer != nil { stopPlayback(); return }
        guard let info, info.events > 0 else { return }
        stopFollowing()
        if selected == info.events { select(0) }
        play.image = NSImage(systemSymbolName: "pause.fill", accessibilityDescription: "Pause")
        play.setAccessibilityLabel("Pause")
        play.toolTip = "Pause playback (Space)"
        let increment = max(1, info.events / 360)
        timer = Timer.scheduledTimer(withTimeInterval: 1.0 / 60, repeats: true) { [weak self] _ in
            guard let self, let info = self.info else { return }
            self.select(min(self.selected + increment, info.events))
            if self.selected == info.events { self.stopPlayback() }
        }
    }

    private func stopPlayback() {
        timer?.invalidate()
        timer = nil
        play.image = NSImage(systemSymbolName: "play.fill", accessibilityDescription: "Play")
        play.setAccessibilityLabel("Play")
        play.toolTip = "Play the trace (Space)"
    }

    private func select(_ event: Int) {
        guard let info else { return }
        selected = min(max(0, event), info.events)
        updateControls()
        requestFrame()
    }

    private func updateControls() {
        let count = info?.events ?? 0
        counter.stringValue = "Event \(selected) / \(count)"
        slider.maxValue = Double(max(1, count))
        slider.integerValue = selected
        slider.isEnabled = count > 0
        previous.isEnabled = selected > 0
        next.isEnabled = selected < count
        play.isEnabled = count > 0
        fit.isEnabled = info != nil
        follow.isHidden = info?.complete != false
    }

    private func requestFrame() {
        updateArenaScroller()
        guard let info else { return }
        wanted = FrameRequest(event: selected, visualFirst: map.first,
                              rows: info.tree.bounds(first: map.first, count: layoutRows), range: map.range,
                              addresses: info.axis.addresses(in: map.range))
        startFrame()
    }

    private func startFrame() {
        guard !rendering, let session, let request = wanted else { return }
        rendering = true
        wanted = nil
        let token = generation
        worker.async { [weak self] in
            let result = Result { try session.frame(request) }
            DispatchQueue.main.async {
                guard let self, self.generation == token, self.session === session else { return }
                self.rendering = false
                switch result {
                case .failure(let error):
                    self.wanted = nil
                    self.showError(error.localizedDescription)
                case .success(let next):
                    if request.range == self.map.range && request.visualFirst == self.map.first {
                        self.frame = next
                        self.map.blocks = next.blocks
                        self.map.displayedEvent = request.event
                        self.map.update()
                        self.selecting = true
                        self.table.reloadData()
                        if let row = next.activities.firstIndex(where: { $0.number == request.event }) {
                            self.table.selectRowIndexes(IndexSet(integer: row), byExtendingSelection: false)
                        } else {
                            self.table.deselectAll(nil)
                        }
                        self.selecting = false
                    }
                    self.startFrame()
                }
            }
        }
    }

    @objc private func toggleFollow() {
        guard let info, !info.complete else { return }
        stopPlayback()
        if following {
            stopFollowing()
        } else {
            following = true
            follow.title = "Pause live"
            follow.toolTip = "Stay at the current event while capture continues"
            if polling == nil { startPolling() }
            pull()
            select(info.events)
        }
        updateStatus(info)
    }

    private func stopFollowing() {
        following = false
        follow.title = "Follow live"
        follow.toolTip = "Jump to the latest event and follow the recording"
        if let info { updateStatus(info) }
    }

    private func updateStatus(_ info: TraceInfo) {
        let name = window?.representedURL?.lastPathComponent ?? ""
        status.stringValue = info.complete ? name
            : (following ? "Following live · " : "Incomplete trace · ") + name
    }

    private func startPolling() {
        let timer = Timer(timeInterval: 0.05, repeats: true) { [weak self] _ in self?.pull() }
        RunLoop.main.add(timer, forMode: .common)
        polling = timer
    }

    private func stopPolling() {
        polling?.invalidate()
        polling = nil
    }

    private func pull() {
        guard !pulling, let session else { return }
        pulling = true
        let token = generation
        worker.async { [weak self] in
            let result = Result { try session.pull() }
            DispatchQueue.main.async {
                guard let self, self.generation == token else { return }
                self.pulling = false
                switch result {
                case .failure(let error): self.showError(error.localizedDescription)
                case .success(let info):
                    if let info { self.updateLive(info) }
                }
            }
        }
    }

    private func updateLive(_ next: TraceInfo) {
        if let old = info, old.axis != next.axis {
            if map.range == old.axis.extent {
                map.range = next.axis.extent
            } else {
                let addresses = old.axis.addresses(in: map.range)
                map.range = next.axis.viewport(for: addresses) ?? next.axis.extent
            }
        }
        map.axis = next.axis
        info = next
        if map.labels.count != next.labels.count {
            let top = map.first > 1 ? map.tree.order[map.first] : nil
            map.labels = next.labels
            if let top { map.first = min(next.tree.positions[top], maxFirstArena) }
            surface.needsLayout = true
        }
        map.tree = next.tree
        if next.events != 0 { map.plotMessage = "" }
        updateStatus(next)
        select(following ? next.events : selected)
        if next.complete {
            stopPolling()
            stopFollowing()
        }
    }

    private func scrollMap(_ event: NSEvent) {
        guard let info else { return }
        if event.modifierFlags.contains(.command) {
            zoom(by: exp(Double(event.scrollingDeltaY) * 0.016))
        } else if abs(event.scrollingDeltaX) > abs(event.scrollingDeltaY) {
            let full = info.axis.extent
            let range = map.range
            let movement = Double(range.width) * abs(Double(event.scrollingDeltaX)) / Double(max(1, map.bounds.width))
            let delta = UInt64(min(movement, Double(Int64.max / 2)))
            let low = event.scrollingDeltaX > 0
                ? range.low - min(delta, range.low - full.low)
                : range.low + min(delta, full.high - range.high)
            map.range = AddressRange(low: low, high: low + range.width)
            requestFrame()
        } else {
            rowOffset -= event.scrollingDeltaY
            let stepSize: CGFloat = event.hasPreciseScrollingDeltas ? 22 : 1
            let delta = Int(rowOffset / stepSize)
            rowOffset -= CGFloat(delta) * stepSize
            scrollToArena(map.first + delta)
        }
    }

    private func zoom(by factor: Double) {
        guard let info, factor.isFinite, factor > 0 else { return }
        let full = info.axis.extent
        let range = map.range
        let target = Double(range.width) / factor
        let rawWidth = target >= Double(full.width) ? full.width : UInt64(max(1, target))
        let width = min(full.width, max(min(32, full.width), rawWidth))
        let middle = range.low + range.width / 2
        let low = min(full.high - width, max(full.low, middle - min(middle, width / 2)))
        map.range = AddressRange(low: low, high: low + width)
        requestFrame()
    }

    func numberOfRows(in tableView: NSTableView) -> Int { frame.activities.count }

    func tableView(_ tableView: NSTableView, viewFor column: NSTableColumn?, row: Int) -> NSView? {
        let activity = frame.activities[row]
        let name = column?.identifier.rawValue
        let value: String
        switch name {
        case "EVENT": value = String(activity.number)
        case "OPERATION": value = activity.operationName
        case "ARENA":
            if activity.arena == 0 { value = "Heap" }
            else if activity.row == 0 { value = "Arena #\(activity.arena) · backing" }
            else { value = "Arena #\(activity.arena)" }
        case "ADDRESS": value = activity.address == 0 ? "—" : String(format: "0x%016llX", activity.address)
        default: value = activity.bytes.isMultiple(of: 1024) && activity.bytes > 0
            ? "\(activity.bytes / 1024) KiB" : "\(activity.bytes) B"
        }
        let cell = textLabel(value, size: 13)
        if name == "ADDRESS" || name == "SIZE" || name == "EVENT" {
            cell.font = .monospacedSystemFont(ofSize: 12, weight: .regular)
        }
        if name == "SIZE" { cell.alignment = .right }
        cell.lineBreakMode = .byTruncatingMiddle
        if activity.row > 0, let labels = info?.labels { cell.toolTip = labels[activity.row] }
        return cell
    }

    @objc private func focusEventAddress() {
        let row = table.clickedRow
        guard let info, row >= 0, row < frame.activities.count else { return }
        let activity = frame.activities[row]
        let (end, overflow) = activity.address.addingReportingOverflow(activity.bytes)
        guard activity.address != 0, activity.bytes > 0, !overflow,
              let block = info.axis.project(AddressRange(low: activity.address, high: end)) else { return }
        let full = info.axis.extent
        let padding = min(max(16, activity.bytes), full.width)
        let low = block.low - min(padding, block.low)
        let high = block.high + min(padding, full.high - block.high)
        map.range = AddressRange(low: low, high: high)
        if activity.row > 0 {
            map.first = min(info.tree.positions[activity.row], maxFirstArena)
        }
        select(activity.number)
    }

    func tableViewSelectionDidChange(_ notification: Notification) {
        let row = table.selectedRow
        guard !selecting, row >= 0, row < frame.activities.count else { return }
        stopPlayback()
        stopFollowing()
        select(frame.activities[row].number)
    }
}
