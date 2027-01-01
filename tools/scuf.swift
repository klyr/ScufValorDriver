// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Julien Barbot <julien.barbot@gmail.com>

import Foundation
import IOKit
import IOKit.hid

let usage = """
usage: scuf <command>
  details                  controller and driver information
  test                     live view of input, axis ranges and report rate
  rumble [strong] [weak]   run the motors for 1 second (0-100, default 50)
"""

// Order matches the bits of the report's button field, then the Share byte
let buttonNames = ["A", "B", "", "X", "Y", "", "LB", "RB", "", "",
                   "View", "Menu", "Xbox", "L3", "R3", "", "Share"]
let hatNames = ["-", "Up", "Up-Right", "Right", "Down-Right",
                "Down", "Down-Left", "Left", "Up-Left"]
let axisNames = ["LX", "LY", "RX", "RY", "LT", "RT"]

func fail(_ message: String) -> Never {
    FileHandle.standardError.write((message + "\n").data(using: .utf8)!)
    exit(1)
}

// The driver's 17-byte Xbox report
struct State {
    var axes = [Int](repeating: 0, count: 6)   // sticks 0-65535, triggers 0-1023
    var hat = 0
    var buttons = 0

    init?(_ r: UnsafeMutablePointer<UInt8>, _ length: Int) {
        guard length >= 17, r[0] == 1 else { return nil }
        for i in 0..<6 { axes[i] = Int(r[1 + 2 * i]) | Int(r[2 + 2 * i]) << 8 }
        hat = Int(r[13])
        buttons = Int(r[14]) | Int(r[15]) << 8 | Int(r[16]) << 16
    }
}

let manager = IOHIDManagerCreate(kCFAllocatorDefault, IOOptionBits(kIOHIDOptionsTypeNone))
IOHIDManagerSetDeviceMatching(manager,
    [kIOHIDVendorIDKey: 0x045E, kIOHIDProductIDKey: 0x0B13] as CFDictionary)

func openManager() {
    let result = IOHIDManagerOpen(manager, IOOptionBits(kIOHIDOptionsTypeNone))
    if result != kIOReturnSuccess {
        fail(String(format: "Cannot open HID (0x%08x). Allow your terminal in "
             + "System Settings > Privacy & Security > Input Monitoring.", result))
    }
}

func gamepad() -> IOHIDDevice {
    guard let devices = IOHIDManagerCopyDevices(manager) as? Set<IOHIDDevice>,
          let device = devices.first else {
        fail("Gamepad not found. Is the controller plugged in and the driver loaded?")
    }
    return device
}

// MARK: - details

func property(_ service: io_service_t, _ key: String) -> Any? {
    IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)?
        .takeRetainedValue()
}

func row(_ label: String, _ value: Any?) {
    print("  " + label.padding(toLength: 20, withPad: " ", startingAt: 0)
          + (value.map { "\($0)" } ?? "not reported"))
}

func hex(_ value: Any?, _ digits: Int = 2) -> String? {
    (value as? Int).map { String(format: "0x%0*x", digits, $0) }
}

func bcd(_ value: Any?) -> String? {
    (value as? Int).map { String(format: "%x.%02x", $0 >> 8, $0 & 0xFF) }
}

func usbDevice() -> io_service_t {
    let match = IOServiceMatching("IOUSBHostDevice") as NSMutableDictionary
    match["idVendor"] = 0x1B1C
    match["idProduct"] = 0x3A35
    return IOServiceGetMatchingService(kIOMainPortDefault, match)
}

func showUSB(_ device: io_service_t) {
    let get = { property(device, $0) }
    print("USB device")
    row("Vendor", get("USB Vendor Name"))
    row("Product", get("USB Product Name"))
    row("Vendor:Product ID", "1b1c:3a35")
    row("Serial number", get("USB Serial Number"))
    row("Device release", bcd(get("bcdDevice")))
    row("USB version", bcd(get("bcdUSB")))
    let speeds = ["Low (1.5 Mb/s)", "Full (12 Mb/s)", "High (480 Mb/s)", "Super (5 Gb/s)"]
    row("Speed", (get("Device Speed") as? Int).flatMap { speeds.indices.contains($0) ? speeds[$0] : nil })
    row("Class", hex(get("bDeviceClass")))
    row("Subclass", hex(get("bDeviceSubClass")))
    row("Protocol", hex(get("bDeviceProtocol")))
    row("Control packet size", get("bMaxPacketSize0"))
    row("Configurations", get("bNumConfigurations"))
    row("Location", hex(get("locationID"), 8))

    var iterator: io_iterator_t = 0
    IORegistryEntryCreateIterator(device, kIOServicePlane,
        IOOptionBits(kIORegistryIterateRecursively), &iterator)
    while case let child = IOIteratorNext(iterator), child != 0 {
        defer { IOObjectRelease(child) }
        guard IOObjectConformsTo(child, "IOUSBHostInterface") != 0 else { continue }
        print("USB interface \(property(child, "bInterfaceNumber") as? Int ?? -1)")
        row("Class", hex(property(child, "bInterfaceClass")))
        row("Subclass", hex(property(child, "bInterfaceSubClass")))
        row("Protocol", hex(property(child, "bInterfaceProtocol")))
        row("Endpoints", property(child, "bNumEndpoints"))
    }
    IOObjectRelease(iterator)
}

// Pairs of bytes: microphone format, headphone format
func audioFormats(_ data: Data) -> String {
    let names: [UInt8: String] = [0x05: "16 kHz mono", 0x09: "24 kHz mono", 0x10: "48 kHz stereo"]
    let name = { (code: UInt8) in names[code] ?? String(format: "unknown 0x%02x", code) }
    let bytes = [UInt8](data)
    return stride(from: 0, to: bytes.count - 1, by: 2)
        .map { "\(name(bytes[$0 + 1])) (mic \(name(bytes[$0])))" }
        .joined(separator: ", ")
}

func showStream(_ title: String, _ className: String, _ lossLabel: String) {
    let stream = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(className))
    print(title)
    if stream == 0 {
        row("State", "not available")
        return
    }
    row("State", property(stream, "IOAudioEngineState") as? Int == 1 ? "in use" : "idle")
    row("Driver delay", (property(stream, "DelayMs") as? Int).map { "\($0) ms" })
    row(lossLabel, property(stream, "Dropouts"))
    IOObjectRelease(stream)
}

func showDriver(_ driver: io_service_t) {
    let get = { property(driver, $0) }
    print("Controller")
    row("Firmware version", get("FirmwareVersion"))
    row("Hardware version", get("HardwareVersion"))
    row("Address", get("ControllerAddress"))
    row("Power requested", (get("MaxPowerMa") as? Int).map { "\($0) mA" })
    let endpoints = [("Input", "Input"), ("Output", "Output"),
                     ("AudioInput", "Audio input"), ("AudioOutput", "Audio output")]
    for (side, title) in endpoints {
        print("\(title) endpoint")
        row("Address", hex(get("\(side)Endpoint")))
        row("Packet size", (get("\(side)PacketSize") as? Int).map { "\($0) bytes" })
        row("Polling interval", (get("\(side)IntervalMs") as? Int).map {
            "\($0) ms (\(1000 / max($0, 1)) Hz)"
        })
    }
    print("Headset")
    row("State", get("HeadsetState"))
    row("Formats", (get("HeadsetFormats") as? Data).map(audioFormats))
    showStream("Headset sound", "ScufValorSpeakers", "Dropouts")
    showStream("Headset microphone", "ScufValorMicrophone", "Missing packets")
}

func details() {
    let usb = usbDevice()
    if usb == 0 { fail("Controller not connected.") }
    showUSB(usb)
    IOObjectRelease(usb)

    let driver = IOServiceGetMatchingService(kIOMainPortDefault,
                                             IOServiceMatching("ScufValorDriver"))
    if driver == 0 { fail("Driver not attached.") }
    showDriver(driver)
    IOObjectRelease(driver)

    openManager()
    let device = gamepad()
    print("HID gamepad")
    for key in [kIOHIDProductKey, kIOHIDManufacturerKey, kIOHIDTransportKey,
                kIOHIDVendorIDKey, kIOHIDProductIDKey,
                kIOHIDMaxInputReportSizeKey, kIOHIDMaxOutputReportSizeKey] {
        row(key, IOHIDDeviceGetProperty(device, key as CFString))
    }
}

// MARK: - test

var state: State?
var seen = [Set<Int>](repeating: [], count: 6)
var gaps: [Double] = []         // recent intervals between reports, in ms
var lastReport: TimeInterval = 0

func record(_ s: State) {
    let now = ProcessInfo.processInfo.systemUptime
    let gap = (now - lastReport) * 1000
    lastReport = now
    if gap < 100 {              // longer gaps mean nothing was moving
        gaps.append(gap)
        if gaps.count > 500 { gaps.removeFirst() }
    }
    state = s
    for i in 0..<6 { seen[i].insert(s.axes[i]) }
}

func bar(_ value: Double) -> String {   // value from 0 to 1
    let filled = Int((value * 20).rounded())
    return String(repeating: "#", count: filled) + String(repeating: ".", count: 20 - filled)
}

func draw() {
    guard let s = state else { return }
    var text = "\u{1B}[H\u{1B}[2J"      // clear screen
    text += "axis                            value     raw     min     max  values  step\n"
    for i in 0..<6 {
        let position = Double(s.axes[i]) / (i < 4 ? 65535 : 1023)
        var value = i < 4 ? position * 2 - 1 : position
        if i == 1 || i == 3 { value = -value }      // show up as positive
        let sorted = seen[i].sorted()
        let step = zip(sorted.dropFirst(), sorted).map { $0 - $1 }.min() ?? 0
        text += String(format: "%@    [%@]  %+.3f  %6d  %6d  %6d  %6d  %4d\n",
                       axisNames[i], bar(position), value, s.axes[i],
                       sorted.first ?? 0, sorted.last ?? 0, sorted.count, step)
    }
    let pressed = buttonNames.enumerated()
        .filter { !$0.element.isEmpty && s.buttons & (1 << $0.offset) != 0 }
        .map { $0.element }
    text += "\nD-pad    \(s.hat < hatNames.count ? hatNames[s.hat] : "?")"
    text += "\nButtons  \(pressed.joined(separator: " "))"
    if gaps.count >= 50 {
        let median = gaps.sorted()[gaps.count / 2]
        text += String(format: "\nRate     %.0f Hz (%.1f ms between reports)", 1000 / median, median)
    } else {
        text += "\nRate     move a stick in circles to measure"
    }
    print(text + "\n\nCtrl-C to quit")
}

func test() {
    IOHIDManagerRegisterInputReportCallback(manager, { _, _, _, _, _, report, length in
        if let s = State(report, length) { record(s) }
    }, nil)
    IOHIDManagerRegisterDeviceRemovalCallback(manager, { _, _, _, _ in
        fail("Gamepad disconnected.")
    }, nil)
    IOHIDManagerScheduleWithRunLoop(manager, CFRunLoopGetCurrent(),
                                    CFRunLoopMode.defaultMode.rawValue)
    openManager()
    _ = gamepad()
    print("Press a button or move a stick...")
    Timer.scheduledTimer(withTimeInterval: 0.1, repeats: true) { _ in draw() }
    CFRunLoopRun()
}

// MARK: - rumble

func rumble(_ strong: Int, _ weak: Int) {
    openManager()
    let device = gamepad()

    func send(_ a: Int, _ b: Int) -> IOReturn {
        let scale = { (percent: Int) in UInt8(min(max(percent, 0), 100) * 255 / 100) }
        let report: [UInt8] = [0x03, 0x0F, 0, 0, scale(a), scale(b), 0xFF, 0x00, 0x01]
        return IOHIDDeviceSetReport(device, kIOHIDReportTypeOutput, 3, report, report.count)
    }

    signal(SIGINT, SIG_IGN)     // never quit with the motors running
    let result = send(strong, weak)
    if result != kIOReturnSuccess { fail(String(format: "Rumble failed: 0x%08x", result)) }
    Thread.sleep(forTimeInterval: 1)
    if send(0, 0) != kIOReturnSuccess { fail("Could not stop the motors: unplug the controller.") }
}

// MARK: - commands

let arguments = Array(CommandLine.arguments.dropFirst())
switch arguments.first {
case "details": details()
case "test":    test()
case "rumble":
    let levels = arguments.dropFirst().map { Int($0) ?? 50 }
    let strong = levels.first ?? 50
    rumble(strong, levels.count > 1 ? levels[1] : strong)
default:
    print(usage)
}
