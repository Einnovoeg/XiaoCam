package com.xiaocam.app.ble

import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.ParcelUuid
import org.json.JSONObject
import java.util.UUID

/**
 * Bluetooth side of the setup flow.
 *
 * The firmware advertises service 0xA0A0 with three extra characteristics used
 * for Wi-Fi handover:
 *   0xA0A5  write   network name (SSID)
 *   0xA0A6  read + notify   JSON: {"mode","ip","connected","ssid","rssi"}
 *   0xA0A7  write   network password; writing it starts the join
 *
 * The app writes the name, then the password, then watches 0xA0A6 until the
 * camera reports an address. From that moment the app stops using Bluetooth and
 * talks to the camera over HTTP.
 */
data class BleDevice(val name: String, val address: String, val rssi: Int)

@SuppressLint("MissingPermission")   // every call is guarded by the caller's permission check
class CameraBle(private val context: Context) {

    companion object {
        val SERVICE: UUID = uuid16(0xA0A0)
        val CHAR_SSID: UUID = uuid16(0xA0A5)
        val CHAR_NET: UUID = uuid16(0xA0A6)
        val CHAR_PASS: UUID = uuid16(0xA0A7)
        private val CCCD: UUID = uuid16(0x2902)

        // 16-bit Bluetooth UUIDs use the standard base UUID.
        private fun uuid16(short: Int): UUID =
            UUID.fromString(String.format("0000%04x-0000-1000-8000-00805f9b34fb", short))
    }

    private val main = Handler(Looper.getMainLooper())

    private val adapter: BluetoothAdapter? =
        (context.getSystemService(Context.BLUETOOTH_SERVICE) as? BluetoothManager)?.adapter

    private var gatt: BluetoothGatt? = null
    private var ssidChar: BluetoothGattCharacteristic? = null
    private var passChar: BluetoothGattCharacteristic? = null
    private var netChar: BluetoothGattCharacteristic? = null

    var lastNetworkJson: String? = null
        private set

    private val scanCallback = object : ScanCallback() {
        override fun onScanResult(callbackType: Int, result: ScanResult) {
            val name = result.scanRecord?.deviceName ?: result.device.name ?: "XiaoCam"
            main.post { onDevice?.invoke(BleDevice(name, result.device.address, result.rssi)) }
        }

        override fun onScanFailed(errorCode: Int) {
            main.post { onError?.invoke("Bluetooth scan failed (code $errorCode)") }
        }
    }

    private var onDevice: ((BleDevice) -> Unit)? = null
    private var onError: ((String) -> Unit)? = null
    private var onStatus: ((String) -> Unit)? = null
    private var onReady: (() -> Unit)? = null

    val isSupported: Boolean get() = adapter != null
    val isEnabled: Boolean get() = adapter?.isEnabled == true

    /** Look for cameras. Filters by service UUID so other devices do not fill the list. */
    fun startScan(onDevice: (BleDevice) -> Unit, onError: (String) -> Unit) {
        this.onDevice = onDevice
        this.onError = onError
        val scanner = adapter?.bluetoothLeScanner ?: run {
            onError("This phone has no Bluetooth LE")
            return
        }
        val filters = listOf(
            ScanFilter.Builder().setServiceUuid(ParcelUuid(SERVICE)).build(),
            ScanFilter.Builder().setDeviceName("XiaoCam").build(),
        )
        val settings = ScanSettings.Builder()
            .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
            .build()
        scanner.startScan(filters, settings, scanCallback)
    }

    fun stopScan() {
        runCatching { adapter?.bluetoothLeScanner?.stopScan(scanCallback) }
    }

    /**
     * Connect and discover the service. [onReady] fires once the Wi-Fi
     * characteristics are usable.
     */
    fun connect(
        address: String,
        onStatus: (String) -> Unit,
        onReady: () -> Unit,
        onError: (String) -> Unit,
    ) {
        this.onStatus = onStatus
        this.onReady = onReady
        this.onError = onError

        val device = adapter?.getRemoteDevice(address) ?: run {
            onError("Unknown Bluetooth device")
            return
        }
        onStatus("Connecting to the camera…")
        gatt = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            device.connectGatt(context, false, gattCallback, android.bluetooth.BluetoothDevice.TRANSPORT_LE)
        } else {
            device.connectGatt(context, false, gattCallback)
        }
    }

    private val gattCallback = object : BluetoothGattCallback() {
        override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
            if (newState == BluetoothProfile.STATE_CONNECTED) {
                main.post { onStatus?.invoke("Connected. Reading the camera…") }
                g.discoverServices()
            } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
                main.post { onStatus?.invoke("Bluetooth disconnected") }
            }
        }

        override fun onServicesDiscovered(g: BluetoothGatt, status: Int) {
            val service = g.getService(SERVICE)
            if (service == null) {
                main.post { onError?.invoke("This device is not a XiaoCam") }
                return
            }
            ssidChar = service.getCharacteristic(CHAR_SSID)
            passChar = service.getCharacteristic(CHAR_PASS)
            netChar = service.getCharacteristic(CHAR_NET)

            // Notifications carry the address as soon as the camera joins.
            netChar?.let { c ->
                g.setCharacteristicNotification(c, true)
                c.getDescriptor(CCCD)?.let { d ->
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                        g.writeDescriptor(d, android.bluetooth.BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE)
                    } else {
                        @Suppress("DEPRECATION")
                        d.value = android.bluetooth.BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
                        @Suppress("DEPRECATION")
                        g.writeDescriptor(d)
                    }
                }
                g.readCharacteristic(c)
            }
            main.post { onReady?.invoke() }
        }

        override fun onCharacteristicRead(
            g: BluetoothGatt,
            c: BluetoothGattCharacteristic,
            value: ByteArray,
            status: Int,
        ) {
            if (c.uuid == CHAR_NET) handleNetwork(String(value))
        }

        @Deprecated("Deprecated in API 33, kept for older phones")
        override fun onCharacteristicRead(g: BluetoothGatt, c: BluetoothGattCharacteristic, status: Int) {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU && c.uuid == CHAR_NET) {
                @Suppress("DEPRECATION")
                handleNetwork(c.value?.toString(Charsets.UTF_8) ?: "")
            }
        }

        override fun onCharacteristicChanged(
            g: BluetoothGatt,
            c: BluetoothGattCharacteristic,
            value: ByteArray,
        ) {
            if (c.uuid == CHAR_NET) handleNetwork(String(value))
        }

        @Deprecated("Deprecated in API 33, kept for older phones")
        override fun onCharacteristicChanged(g: BluetoothGatt, c: BluetoothGattCharacteristic) {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU && c.uuid == CHAR_NET) {
                @Suppress("DEPRECATION")
                handleNetwork(c.value?.toString(Charsets.UTF_8) ?: "")
            }
        }
    }

    private fun handleNetwork(raw: String) {
        if (!raw.startsWith("{")) return
        lastNetworkJson = raw
        val joined = runCatching { JSONObject(raw).optBoolean("connected") }.getOrDefault(false)
        val ip = runCatching { JSONObject(raw).optString("ip", "") }.getOrDefault("")
        if (joined && ip.isNotEmpty()) main.post { onStatus?.invoke("Joined. Camera is at $ip") }
    }

    /**
     * Send the network details. Returns false when the connection is not ready,
     * so the UI can say why instead of silently doing nothing.
     */
    fun sendWifi(ssid: String, password: String): Boolean {
        val g = gatt ?: return false
        val s = ssidChar ?: return false
        val p = passChar ?: return false

        val okSsid = write(g, s, ssid.toByteArray(Charsets.UTF_8))
        // The password write is what starts the join on the camera, so it goes last.
        val okPass = write(g, p, password.toByteArray(Charsets.UTF_8))
        return okSsid && okPass
    }

    private fun write(g: BluetoothGatt, c: BluetoothGattCharacteristic, data: ByteArray): Boolean {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            g.writeCharacteristic(c, data, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT) ==
                android.bluetooth.BluetoothStatusCodes.SUCCESS
        } else {
            @Suppress("DEPRECATION")
            c.value = data
            @Suppress("DEPRECATION")
            g.writeCharacteristic(c)
        }
    }

    fun close() {
        stopScan()
        runCatching { gatt?.disconnect() }
        runCatching { gatt?.close() }
        gatt = null
        ssidChar = null
        passChar = null
        netChar = null
    }
}
