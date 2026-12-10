package com.homepanel.tab

import android.net.LocalServerSocket
import android.net.LocalSocket
import android.os.Handler
import android.os.Looper
import android.os.Process
import java.io.InputStream
import java.io.PrintWriter
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit

// The panel's USB serial port, for the tablet: a line protocol on a local (abstract Unix) socket, reached from the PC
// with `adb forward tcp:8890 localabstract:homepanel-debug` (tools/android_panel.py does it). Only adb (the shell
// user), root and this app may connect: a TCP port on 127.0.0.1, as it was, could be opened by any app on the tablet
// with network permission, and the port taps the screen and changes the settings. Nothing on the network can connect.
// Each line runs on the main thread (handler) and its reply lines are written back; lines from the app to the bridge
// (CMD|E|call ...) go to every client.
class DebugServer(private val handler: (String) -> List<String>) {
    companion object {
        const val NAME = "homepanel-debug"
        const val LINE_MAX = 512        // longer lines close the connection (the longest command is a CONFIG line)
        const val CLIENTS_MAX = 4
        private const val SHELL_UID = 2000
    }
    private val main = Handler(Looper.getMainLooper())
    private val clients = CopyOnWriteArrayList<PrintWriter>()

    fun start() {
        Thread({
            while (true) {
                try {
                    val ss = LocalServerSocket(NAME)
                    try {
                        while (true) {
                            val s = ss.accept()
                            val uid = try { s.peerCredentials.uid } catch (_: Exception) { -1 }
                            if ((uid != SHELL_UID && uid != 0 && uid != Process.myUid()) || clients.size >= CLIENTS_MAX) {
                                try { s.close() } catch (_: Exception) {}
                                continue
                            }
                            Thread({ serve(s) }, "debug-client").apply { isDaemon = true; start() }
                        }
                    } finally { try { ss.close() } catch (_: Exception) {} }
                } catch (_: Exception) { Thread.sleep(5000) }
            }
        }, "debug-port").apply { isDaemon = true; start() }
    }

    // Called on the main thread (elevator/office calls, SYNC): a socket write there would block the UI behind a slow
    // client, so the lines go out on one writer thread, in order.
    private val writer = java.util.concurrent.Executors.newSingleThreadExecutor { r -> Thread(r, "debug-out").apply { isDaemon = true } }
    fun broadcast(line: String) {
        writer.execute { for (w in clients) synchronized(w) { w.print(line + "\n"); w.flush() } }
    }

    /** One line without its end (\r dropped), null at the end of the stream or when the line is over LINE_MAX. */
    private fun readLine(input: InputStream, buf: ByteArray): String? {
        var n = 0
        while (true) {
            val b = input.read()
            if (b < 0) return null
            if (b == '\n'.code) return String(buf, 0, n, Charsets.UTF_8)
            if (b == '\r'.code) continue
            if (n == buf.size) return null
            buf[n++] = b.toByte()
        }
    }

    private fun serve(s: LocalSocket) {
        val out = PrintWriter(s.outputStream, false)
        clients += out
        try {
            val input = s.inputStream.buffered(1024)
            val buf = ByteArray(LINE_MAX)
            while (true) {
                val line = readLine(input, buf)?.trim() ?: break
                if (line.isEmpty()) continue
                val task = FutureTask { handler(line) }
                main.post(task)
                val reply = try { task.get(10, TimeUnit.SECONDS) } catch (e: Exception) { listOf("ERROR|${e.javaClass.simpleName}") }
                synchronized(out) { for (r in reply) out.print(r + "\n"); out.flush() }
            }
        } catch (_: Exception) {
        } finally { clients -= out; try { s.close() } catch (_: Exception) {} }
    }
}
