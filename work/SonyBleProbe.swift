import CoreBluetooth
import Darwin
import Foundation

final class SonyBleProbe: NSObject, CBCentralManagerDelegate, CBPeripheralDelegate {
    private let sonyService = CBUUID(string: "8000FF00-FF00-FFFF-FFFF-FFFFFFFFFFFF")
    private let statusCharacteristic = CBUUID(string: "FF02")
    private var central: CBCentralManager!
    private var camera: CBPeripheral?
    private var recordCommand: CBCharacteristic?
    /// Deliberately opt-in: the normal diagnostic build must never change a
    /// camera state.  Pass --rec-test only for an explicitly requested live
    /// command test.
    private let recordTestRequested = CommandLine.arguments.contains("--rec-test")
    /// Some Sony services are intentionally inaccessible until a different
    /// application-level pairing flow has completed.  Reads are therefore
    /// opt-in too: default probing is notifications-only and fully passive.
    private let readValuesRequested = CommandLine.arguments.contains("--read-values")
    private var commandSent = false

    override init() {
        super.init()
        central = CBCentralManager(delegate: self, queue: nil)
    }

    func centralManagerDidUpdateState(_ central: CBCentralManager) {
        guard central.state == .poweredOn else {
            print("Bluetooth state: \(central.state.rawValue) (waiting for powered on)")
            return
        }
        print("Scanning for Sony camera…")
        central.scanForPeripherals(withServices: nil, options: [CBCentralManagerScanOptionAllowDuplicatesKey: false])
    }

    func centralManager(_ central: CBCentralManager, didDiscover peripheral: CBPeripheral,
                        advertisementData: [String : Any], rssi RSSI: NSNumber) {
        let name = peripheral.name ?? advertisementData[CBAdvertisementDataLocalNameKey] as? String ?? "unnamed"
        guard camera == nil, name.uppercased().contains("ILCE") else { return }
        print("Found: \(name), RSSI \(RSSI)")
        camera = peripheral
        central.stopScan()
        peripheral.delegate = self
        central.connect(peripheral)
    }

    func centralManager(_ central: CBCentralManager, didConnect peripheral: CBPeripheral) {
        print("Connected. Discovering all camera services…")
        peripheral.discoverServices(nil)
    }

    func centralManager(_ central: CBCentralManager, didFailToConnect peripheral: CBPeripheral, error: Error?) {
        print("Connection failed: \(error?.localizedDescription ?? "unknown error")")
        exit(1)
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverServices error: Error?) {
        if let error { print("Service error: \(error)"); return }
        guard let services = peripheral.services else {
            print("No services found")
            return
        }
        for service in services {
            peripheral.discoverCharacteristics(nil, for: service)
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didDiscoverCharacteristicsFor service: CBService, error: Error?) {
        if let error { print("Characteristic error: \(error)"); return }
        guard let characteristics = service.characteristics else { return }
        for characteristic in characteristics {
            let id = "\(service.uuid.uuidString)/\(characteristic.uuid.uuidString)"
            let props = characteristic.properties
            if props.contains(.notify) || props.contains(.indicate) {
                print("Subscribe: \(id)")
                peripheral.setNotifyValue(true, for: characteristic)
            }
            if readValuesRequested, props.contains(.read) {
                peripheral.readValue(for: characteristic)
            }
            if recordTestRequested, service.uuid == sonyService && characteristic.uuid == CBUUID(string: "FF01") {
                recordCommand = characteristic
                scheduleRecordToggle()
            }
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateNotificationStateFor characteristic: CBCharacteristic, error: Error?) {
        if let error { print("Notification setup error: \(error)"); return }
        print("Notification state \(characteristic.uuid.uuidString): \(characteristic.isNotifying)")
    }

    private func scheduleRecordToggle() {
        guard !commandSent, let camera, let recordCommand else { return }
        commandSent = true
        print("Remote REC test armed. Sending Record Down in 3 seconds…")
        DispatchQueue.main.asyncAfter(deadline: .now() + 3) {
            let down = Data([0x01, 0x0F])
            print("Write FF01: 01 0F (Record Down)")
            camera.writeValue(down, for: recordCommand, type: .withResponse)
            DispatchQueue.main.asyncAfter(deadline: .now() + 1) {
                let up = Data([0x01, 0x0E])
                print("Write FF01: 01 0E (Record Up)")
                camera.writeValue(up, for: recordCommand, type: .withResponse)
            }
        }
    }

    func peripheral(_ peripheral: CBPeripheral, didWriteValueFor characteristic: CBCharacteristic, error: Error?) {
        print("Write result \(characteristic.uuid.uuidString): \(error?.localizedDescription ?? "OK")")
    }

    func peripheral(_ peripheral: CBPeripheral, didUpdateValueFor characteristic: CBCharacteristic, error: Error?) {
        if let error { print("Value error: \(error)"); return }
        let bytes = characteristic.value?.map { String(format: "%02X", $0) }.joined(separator: " ") ?? "<empty>"
        let now = ISO8601DateFormatter().string(from: Date())
        print("[\(now)] \(characteristic.service?.uuid.uuidString ?? "?")/\(characteristic.uuid.uuidString): \(bytes)")
    }
}

setbuf(stdout, nil)
if CommandLine.arguments.contains("--rec-test") {
    print("Sony BLE probe: REC test ENABLED")
} else if CommandLine.arguments.contains("--read-values") {
    print("Sony BLE probe: READ-ONLY + reads (no camera commands will be sent)")
} else {
    print("Sony BLE probe: NOTIFICATIONS-ONLY (no camera commands or reads)")
}
let probe = SonyBleProbe()
RunLoop.main.run()
