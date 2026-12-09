package com.xiaocam.app

import android.Manifest
import android.content.pm.PackageManager
import android.graphics.Bitmap
import android.os.Build
import android.os.Bundle
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Tab
import androidx.compose.material3.TabRow
import androidx.compose.material3.Text
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.content.ContextCompat
import com.xiaocam.app.ble.BleDevice
import com.xiaocam.app.ble.CameraBle
import com.xiaocam.app.data.CameraConfig
import com.xiaocam.app.data.CameraPrefs
import com.xiaocam.app.net.CameraApi
import com.xiaocam.app.net.MjpegStream
import com.xiaocam.app.util.Saver
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

private val Amber = Color(0xFFF0A822)
private val Ink = Color(0xFFE6EDF3)
private val Dim = Color(0xFF9AA7B4)
private val PanelLine = Color(0xFF243040)
private val Danger = Color(0xFFE5534B)

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContent {
            MaterialTheme(
                colorScheme = darkColorScheme(
                    primary = Amber,
                    onPrimary = Color.Black,
                    background = Color(0xFF0B0F14),
                    surface = Color(0xFF111823),
                    onSurface = Ink,
                )
            ) { Surface(color = MaterialTheme.colorScheme.background) { CameraApp() } }
        }
    }
}

/** Everything the two screens need, kept in one place. */
private class Controller(
    private val context: android.content.Context,
    private val prefs: CameraPrefs,
) {
    var host by mutableStateOf(prefs.load().host)
    var user by mutableStateOf(prefs.load().username)
    var pass by mutableStateOf(prefs.load().password)

    var status by mutableStateOf<com.xiaocam.app.net.CameraStatus?>(null)
    var frame by mutableStateOf<Bitmap?>(null)
    var streaming by mutableStateOf(false)
    var busy by mutableStateOf(false)
    var message by mutableStateOf<String?>(null)
    var messageIsError by mutableStateOf(false)

    var bleDevices by mutableStateOf<List<BleDevice>>(emptyList())
    var bleScanning by mutableStateOf(false)
    var bleStatus by mutableStateOf<String?>(null)
    var wifiSsid by mutableStateOf("")
    var wifiPass by mutableStateOf("")

    fun api(): CameraApi = CameraApi(
        CameraConfig(host = host, username = user, password = pass)
    )

    fun saveConfig() {
        prefs.save(CameraConfig(host = host, username = user, password = pass))
    }

    fun say(text: String, isError: Boolean = false) {
        message = text
        messageIsError = isError
    }

    /** Save a downloaded byte array and report the result. */
    suspend fun saveBytes(bytes: ByteArray, name: String, mime: String) {
        val where = withContext(Dispatchers.IO) { Saver.save(context, bytes, name, mime) }
        say("Saved $where")
    }

    fun stamp(): String =
        SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(Date())
}

@Composable
private fun CameraApp() {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val prefs = remember { CameraPrefs(context) }
    val ctl = remember { Controller(context, prefs) }
    val ble = remember { CameraBle(context) }
    var tab by remember { mutableStateOf(0) }

    val permissionLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions()
    ) { granted ->
        val ok = granted.values.all { it }
        ctl.say(if (ok) "Permission granted." else "Permission was refused.", !ok)
    }

    // Android 8 and 9 need a storage permission to write into Downloads.
    // Android 10 and newer use MediaStore, which needs nothing.
    LaunchedEffect(Unit) {
        if (Build.VERSION.SDK_INT <= Build.VERSION_CODES.P) {
            val granted = ContextCompat.checkSelfPermission(
                context, Manifest.permission.WRITE_EXTERNAL_STORAGE
            ) == PackageManager.PERMISSION_GRANTED
            if (!granted) {
                permissionLauncher.launch(arrayOf(Manifest.permission.WRITE_EXTERNAL_STORAGE))
            }
        }
    }

    fun needBluetooth(): Boolean {
        if (!ble.isSupported) { ctl.say("This phone has no Bluetooth LE.", true); return false }
        if (!ble.isEnabled) { ctl.say("Turn Bluetooth on first.", true); return false }
        val needed = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            arrayOf(Manifest.permission.BLUETOOTH_SCAN, Manifest.permission.BLUETOOTH_CONNECT)
        } else {
            arrayOf(Manifest.permission.ACCESS_FINE_LOCATION)
        }
        val missing = needed.filter {
            ContextCompat.checkSelfPermission(context, it) != PackageManager.PERMISSION_GRANTED
        }
        if (missing.isNotEmpty()) {
            permissionLauncher.launch(missing.toTypedArray())
            return false
        }
        return true
    }

    // Refresh the status line while a camera address is known.
    LaunchedEffect(ctl.host) {
        while (true) {
            if (ctl.host.isNotBlank()) {
                runCatching { ctl.status = ctl.api().status() }
            }
            kotlinx.coroutines.delay(3000)
        }
    }

    DisposableEffect(Unit) {
        onDispose {
            ble.close()
        }
    }

    Column(Modifier.fillMaxSize().padding(16.dp)) {
        Text("XiaoCam", color = Amber, fontSize = 22.sp)
        Text("Camera app for the XIAO ESP32-S3 Sense", color = Dim, fontSize = 12.sp)
        Spacer(Modifier.height(12.dp))

        TabRow(selectedTabIndex = tab, containerColor = Color(0xFF111823), contentColor = Amber) {
            Tab(selected = tab == 0, onClick = { tab = 0 }, text = { Text("Camera") })
            Tab(selected = tab == 1, onClick = { tab = 1 }, text = { Text("Setup") })
        }
        Spacer(Modifier.height(12.dp))

        // The message line is pinned below the page content so it is always
        // visible. It is the only feedback for saves and stream errors.
        Box(Modifier.weight(1f)) {
            if (tab == 0) {
                CameraTab(ctl, scope, ble)
            } else {
                SetupTab(ctl, scope, ble, ::needBluetooth)
            }
        }

        ctl.message?.let { msg ->
            Spacer(Modifier.height(8.dp))
            Text(msg, color = if (ctl.messageIsError) Danger else Amber, fontSize = 13.sp)
        }
    }
}

// ---------------------------------------------------------------------------
// Camera tab: the stream and the save buttons.
// ---------------------------------------------------------------------------
@Composable
private fun CameraTab(
    ctl: Controller,
    scope: kotlinx.coroutines.CoroutineScope,
    ble: CameraBle,
) {
    val stream = remember { mutableStateOf<MjpegStream?>(null) }

    DisposableEffect(Unit) {
        onDispose { stream.value?.stop() }
    }

    Column(Modifier.fillMaxSize().verticalScroll(rememberScrollState())) {
        Box(
            Modifier
                .fillMaxWidth()
                .height(240.dp)
                .background(Color.Black, RoundedCornerShape(12.dp)),
            contentAlignment = Alignment.Center,
        ) {
            val f = ctl.frame
            if (f != null) {
                Image(
                    bitmap = f.asImageBitmap(),
                    contentDescription = "Live picture from the camera",
                    modifier = Modifier.fillMaxSize(),
                    contentScale = ContentScale.Fit,
                )
            } else {
                Text(
                    if (ctl.streaming) "Waiting for the first picture…" else "Stream is off",
                    color = Dim,
                    fontSize = 13.sp,
                )
            }
        }

        Spacer(Modifier.height(10.dp))
        val s = ctl.status
        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            Stat("Battery", if (s?.power == true) "${s.battery}%" else "--", Modifier.weight(1f))
            Stat("Recording", if (s?.recording == true) "Yes" else "No", Modifier.weight(1f))
            Stat("SD card", if (s?.sdAvailable == true) "Ready" else "None", Modifier.weight(1f))
        }

        Spacer(Modifier.height(14.dp))
        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            Button(
                onClick = {
                    if (ctl.streaming) {
                        stream.value?.stop()
                        ctl.streaming = false
                        ctl.frame = null
                    } else {
                        ctl.saveConfig()
                        val m = MjpegStream(ctl.api().streamClientForMjpeg, ctl.api().streamRequest())
                        stream.value = m
                        ctl.streaming = true
                        m.start(
                            scope = scope,
                            onFrame = { bmp -> ctl.frame = bmp },
                            onState = { text ->
                                if (text.isNotEmpty()) {
                                    ctl.streaming = false
                                    ctl.say(text, true)
                                }
                            },
                        )
                    }
                },
                modifier = Modifier.weight(1f),
                colors = ButtonDefaults.buttonColors(containerColor = if (ctl.streaming) Color(0xFF2A3646) else Amber),
            ) { Text(if (ctl.streaming) "Stop stream" else "Start stream") }
        }

        Spacer(Modifier.height(8.dp))
        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            OutlinedButton(
                onClick = {
                    scope.launch {
                        try {
                            val bytes = ctl.api().capture()
                            ctl.saveBytes(bytes, "xiaocam_${ctl.stamp()}.jpg", "image/jpeg")
                        } catch (e: Exception) {
                            ctl.say("Picture failed. ${e.message}", true)
                        }
                    }
                },
                modifier = Modifier.weight(1f),
            ) { Text("Save picture") }
            OutlinedButton(
                onClick = {
                    scope.launch {
                        ctl.say("Recording 10 seconds of sound…")
                        try {
                            val bytes = ctl.api().audio(10)
                            ctl.saveBytes(bytes, "xiaocam_${ctl.stamp()}.wav", "audio/wav")
                        } catch (e: Exception) {
                            ctl.say("Sound failed. ${e.message}", true)
                        }
                    }
                },
                modifier = Modifier.weight(1f),
            ) { Text("Save sound") }
        }

        Spacer(Modifier.height(8.dp))
        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            OutlinedButton(
                onClick = {
                    scope.launch {
                        ctl.say("Downloading the current clip…")
                        try {
                            val bytes = ctl.api().downloadClip()
                            ctl.saveBytes(bytes, "xiaocam_${ctl.stamp()}.tar", "application/x-tar")
                        } catch (e: Exception) {
                            ctl.say("Clip failed. ${e.message}", true)
                        }
                    }
                },
                modifier = Modifier.weight(1f),
            ) { Text("Download clip") }
            OutlinedButton(
                onClick = {
                    scope.launch {
                        try {
                            val next = !(ctl.status?.recording ?: false)
                            ctl.api().setRecording(next)
                            ctl.status = ctl.api().status()
                            ctl.say(if (next) "Recording on." else "Recording off.")
                        } catch (e: Exception) {
                            ctl.say("Record failed. ${e.message}", true)
                        }
                    }
                },
                modifier = Modifier.weight(1f),
            ) { Text(if (ctl.status?.recording == true) "Stop recording" else "Start recording") }
        }

        Spacer(Modifier.height(12.dp))
        Text(
            "Pictures go to Pictures/XiaoCam and sound to Music/XiaoCam. A clip downloads as a .tar of frames.",
            color = Dim,
            fontSize = 11.sp,
        )
    }
}

@Composable
private fun Stat(label: String, value: String, modifier: Modifier = Modifier) {
    Card(
        modifier = modifier,
        colors = CardDefaults.cardColors(containerColor = Color(0xFF141C27)),
    ) {
        Column(Modifier.padding(10.dp)) {
            Text(value, color = Ink, fontSize = 16.sp)
            Text(label.uppercase(), color = Dim, fontSize = 10.sp)
        }
    }
}

// ---------------------------------------------------------------------------
// Setup tab: address, login, and Wi-Fi over Bluetooth.
// ---------------------------------------------------------------------------
@Composable
private fun SetupTab(
    ctl: Controller,
    scope: kotlinx.coroutines.CoroutineScope,
    ble: CameraBle,
    needBluetooth: () -> Boolean,
) {
    val scroll = rememberScrollState()

    Column(Modifier.fillMaxSize().verticalScroll(scroll)) {
        Section("Camera address") {
            OutlinedTextField(
                value = ctl.host,
                onValueChange = { ctl.host = it },
                label = { Text("Address") },
                placeholder = { Text("192.168.4.1") },
                singleLine = true,
                modifier = Modifier.fillMaxWidth(),
            )
            Spacer(Modifier.height(8.dp))
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                OutlinedTextField(
                    value = ctl.user,
                    onValueChange = { ctl.user = it },
                    label = { Text("Login (optional)") },
                    singleLine = true,
                    modifier = Modifier.weight(1f),
                )
                OutlinedTextField(
                    value = ctl.pass,
                    onValueChange = { ctl.pass = it },
                    label = { Text("Password") },
                    singleLine = true,
                    visualTransformation = PasswordVisualTransformation(),
                    keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Password),
                    modifier = Modifier.weight(1f),
                )
            }
            Spacer(Modifier.height(10.dp))
            Button(
                onClick = {
                    ctl.saveConfig()
                    scope.launch {
                        try {
                            ctl.status = ctl.api().status()
                            ctl.say("Camera answered at ${ctl.host}.")
                        } catch (e: Exception) {
                            ctl.say("No answer from ${ctl.host}. ${e.message}", true)
                        }
                    }
                },
            ) { Text("Save and test") }
        }

        Spacer(Modifier.height(12.dp))
        Section("Connect a new camera over Bluetooth") {
            Text(
                "Bluetooth finds the camera and sends your Wi-Fi details. After that the app uses Wi-Fi only.",
                color = Dim,
                fontSize = 12.sp,
            )
            Spacer(Modifier.height(10.dp))
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                Button(
                    onClick = {
                        if (!needBluetooth()) return@Button
                        ctl.bleDevices = emptyList()
                        ctl.bleScanning = true
                        ctl.bleStatus = "Looking for cameras…"
                        ble.startScan(
                            onDevice = { d ->
                                if (ctl.bleDevices.none { it.address == d.address }) {
                                    ctl.bleDevices = ctl.bleDevices + d
                                }
                            },
                            onError = { msg -> ctl.bleStatus = msg },
                        )
                        scope.launch {
                            kotlinx.coroutines.delay(8000)
                            ble.stopScan()
                            ctl.bleScanning = false
                            if (ctl.bleDevices.isEmpty()) ctl.bleStatus = "No camera found. Is it powered on?"
                        }
                    },
                    enabled = !ctl.bleScanning,
                ) {
                    if (ctl.bleScanning) {
                        CircularProgressIndicator(Modifier.width(16.dp).height(16.dp), color = Color.Black)
                        Spacer(Modifier.width(8.dp))
                    }
                    Text(if (ctl.bleScanning) "Scanning" else "Find cameras")
                }
            }

            ctl.bleStatus?.let {
                Spacer(Modifier.height(8.dp))
                Text(it, color = Dim, fontSize = 12.sp)
            }

            ctl.bleDevices.forEach { d ->
                Spacer(Modifier.height(6.dp))
                OutlinedButton(
                    onClick = {
                        ble.connect(
                            address = d.address,
                            onStatus = { msg -> ctl.bleStatus = msg },
                            onReady = { ctl.bleStatus = "Ready. Type your Wi-Fi name and password." },
                            onError = { msg -> ctl.bleStatus = msg },
                        )
                    },
                    modifier = Modifier.fillMaxWidth(),
                ) { Text("${d.name}  ${d.address}  (${d.rssi} dBm)") }
            }

            Spacer(Modifier.height(10.dp))
            OutlinedTextField(
                value = ctl.wifiSsid,
                onValueChange = { ctl.wifiSsid = it },
                label = { Text("Wi-Fi name") },
                singleLine = true,
                modifier = Modifier.fillMaxWidth(),
            )
            Spacer(Modifier.height(8.dp))
            OutlinedTextField(
                value = ctl.wifiPass,
                onValueChange = { ctl.wifiPass = it },
                label = { Text("Wi-Fi password") },
                singleLine = true,
                visualTransformation = PasswordVisualTransformation(),
                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Password),
                modifier = Modifier.fillMaxWidth(),
            )
            Spacer(Modifier.height(10.dp))
            Button(
                onClick = {
                    if (ctl.wifiSsid.isBlank()) { ctl.say("Type the Wi-Fi name first.", true); return@Button }
                    val ok = ble.sendWifi(ctl.wifiSsid, ctl.wifiPass)
                    ctl.bleStatus = if (ok) "Sent. The camera is joining…" else "Not connected over Bluetooth yet."
                },
                modifier = Modifier.fillMaxWidth(),
            ) { Text("Send Wi-Fi to the camera") }
            Text(
                "The camera restarts advertising on its own access point if the join fails. You can then use 192.168.4.1.",
                color = Dim,
                fontSize = 11.sp,
            )
        }
    }
}

@Composable
private fun Section(title: String, content: @Composable () -> Unit) {
    Card(
        colors = CardDefaults.cardColors(containerColor = Color(0xFF111823)),
        shape = RoundedCornerShape(12.dp),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(Modifier.padding(14.dp)) {
            Text(title.uppercase(), color = Dim, fontSize = 10.sp, letterSpacing = 1.sp)
            Spacer(Modifier.height(8.dp))
            content()
        }
    }
}
