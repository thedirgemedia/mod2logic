//
//  Mod2Logic - drop tracker songs on the window or the app icon.
//
import AppKit

final class DropView: NSView {
	var onFiles: (([URL]) -> Void)?
	private var highlighted = false { didSet { needsDisplay = true } }

	override init(frame: NSRect) {
		super.init(frame: frame)
		registerForDraggedTypes([.fileURL])
	}
	required init?(coder: NSCoder) { fatalError() }

	private func urls(_ info: NSDraggingInfo) -> [URL] {
		(info.draggingPasteboard.readObjects(forClasses: [NSURL.self],
			options: [.urlReadingFileURLsOnly: true]) as? [URL]) ?? []
	}
	override func draggingEntered(_ sender: NSDraggingInfo) -> NSDragOperation {
		let ok = !urls(sender).isEmpty
		highlighted = ok
		return ok ? .copy : []
	}
	override func draggingExited(_ sender: NSDraggingInfo?) { highlighted = false }
	override func performDragOperation(_ sender: NSDraggingInfo) -> Bool {
		highlighted = false
		let u = urls(sender)
		guard !u.isEmpty else { return false }
		onFiles?(u)
		return true
	}
	override func draw(_ dirtyRect: NSRect) {
		let r = bounds.insetBy(dx: 14, dy: 14)
		let path = NSBezierPath(roundedRect: r, xRadius: 14, yRadius: 14)
		path.lineWidth = 2
		path.setLineDash([8, 6], count: 2, phase: 0)
		(highlighted ? NSColor.controlAccentColor : NSColor.tertiaryLabelColor).setStroke()
		if highlighted { NSColor.controlAccentColor.withAlphaComponent(0.08).setFill(); path.fill() }
		path.stroke()
	}
}

final class AppDelegate: NSObject, NSApplicationDelegate {
	var window: NSWindow!
	let status = NSTextField(wrappingLabelWithString: "")
	let showButton = NSButton(title: "Show in Finder", target: nil, action: nil)
	var lastOutput: URL?
	var busy = false
	var pending: [URL] = []

	func applicationDidFinishLaunching(_ note: Notification) {
		if let tpl = Bundle.main.path(forResource: "Mod2Logic Template", ofType: "logicx") {
			m2l_set_logic_template(tpl)
		}
		window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 460, height: 320),
						  styleMask: [.titled, .closable, .miniaturizable], backing: .buffered, defer: false)
		window.title = "Mod2Logic"
		window.center()

		let drop = DropView(frame: NSRect(x: 0, y: 0, width: 460, height: 320))
		drop.onFiles = { [weak self] in self?.convert($0) }

		let title = NSTextField(labelWithString: "Drop a tracker song here")
		title.font = .systemFont(ofSize: 17, weight: .semibold)
		title.alignment = .center
		let sub = NSTextField(wrappingLabelWithString: "MOD, XM, S3M, IT, MPTM, MO3, MED, PlayerPRO MADH/MADK and more. Each song becomes a Logic project with one Sampler track per instrument, in a folder next to the song.")
		sub.alignment = .center
		sub.textColor = .secondaryLabelColor
		let choose = NSButton(title: "Choose File…", target: self, action: #selector(chooseFile))
		status.alignment = .center
		status.font = .systemFont(ofSize: 12)
		showButton.target = self
		showButton.action = #selector(showInFinder)
		showButton.isHidden = true

		sub.preferredMaxLayoutWidth = 360
		status.preferredMaxLayoutWidth = 360
		let stack = NSStackView(views: [title, sub, choose, status, showButton])
		stack.orientation = .vertical
		stack.spacing = 12
		stack.alignment = .centerX
		stack.translatesAutoresizingMaskIntoConstraints = false
		drop.addSubview(stack)
		NSLayoutConstraint.activate([
			stack.centerXAnchor.constraint(equalTo: drop.centerXAnchor),
			stack.centerYAnchor.constraint(equalTo: drop.centerYAnchor),
			stack.widthAnchor.constraint(equalToConstant: 360),
		])
		window.contentView = drop
		window.makeKeyAndOrderFront(nil)
		NSApp.activate(ignoringOtherApps: true)
		if !pending.isEmpty { let p = pending; pending = []; convert(p) }
	}

	func application(_ app: NSApplication, open urls: [URL]) {
		if window == nil { pending += urls } else { convert(urls) }
	}
	func applicationShouldTerminateAfterLastWindowClosed(_ s: NSApplication) -> Bool { true }

	@objc func chooseFile() {
		let p = NSOpenPanel()
		p.allowsMultipleSelection = true
		p.canChooseDirectories = false
		p.message = "Choose one or more tracker songs"
		p.beginSheetModal(for: window) { [weak self] r in
			if r == .OK { self?.convert(p.urls) }
		}
	}
	@objc func showInFinder() {
		if let u = lastOutput { NSWorkspace.shared.activateFileViewerSelecting([u]) }
	}

	func convert(_ urls: [URL]) {
		guard !busy else { NSSound.beep(); return }
		busy = true
		showButton.isHidden = true
		status.textColor = .labelColor
		status.stringValue = "Converting \(urls.count == 1 ? urls[0].lastPathComponent : "\(urls.count) files")…"
		DispatchQueue.global(qos: .userInitiated).async {
			var lines: [String] = []
			var lastOut: URL?
			var failed = 0
			for u in urls {
				var rep = M2LReport()
				var err = [CChar](repeating: 0, count: 512)
				let rc = u.withUnsafeFileSystemRepresentation { path -> Int32 in
					guard let path = path else { return -1 }
					return M2LConvertFile(path, nil, &rep, &err, Int32(err.count))
				}
				if rc == 0 {
					let dir = withUnsafeBytes(of: rep.outDir) { String(cString: $0.bindMemory(to: CChar.self).baseAddress!) }
					lastOut = URL(fileURLWithPath: dir)
					var line = "✓ \(u.lastPathComponent): \(rep.tracks) tracks, \(rep.presets) instruments, \(rep.notes) notes, \(Int(rep.seconds.rounded())) s"
					let project = withUnsafeBytes(of: rep.logicProject) { String(cString: $0.bindMemory(to: CChar.self).baseAddress!) }
					let note = withUnsafeBytes(of: rep.logicNote) { String(cString: $0.bindMemory(to: CChar.self).baseAddress!) }
					if !project.isEmpty { line += "\n  Logic project: \((project as NSString).lastPathComponent)" }
					if !note.isEmpty { line += "\n  Logic project: \(note)" }
					lines.append(line)
				} else {
					failed += 1
					lines.append("✗ \(u.lastPathComponent): \(String(cString: err))")
				}
			}
			DispatchQueue.main.async {
				self.busy = false
				self.lastOutput = lastOut
				self.showButton.isHidden = (lastOut == nil)
				self.status.textColor = failed > 0 ? .systemRed : .labelColor
				self.status.stringValue = lines.joined(separator: "\n")
				if failed == 0, let o = lastOut, urls.count == 1 {
					NSWorkspace.shared.activateFileViewerSelecting([o])
				}
			}
		}
	}
}

let app = NSApplication.shared
let delegate = AppDelegate()
app.delegate = delegate
app.setActivationPolicy(.regular)
app.run()
