package com.homepanel.tab

import android.os.Handler
import android.os.Looper
import java.io.BufferedReader
import java.io.InputStreamReader
import java.io.PrintWriter
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit

// The panel's USB serial port, for the tablet: a line protocol on 127.0.0.1 only (reach it from the PC with
// `adb forward tcp:8890 tcp:8890`). Nothing on the network can connect. Each line runs on the main thread
// (handler) and its reply lines are written back; lines from the app to the bridge (CMD|E|call ...) go to every client.
class DebugServer(private val port: Int, private val handler: (String) -> List<String>) {
    private val main = Handler(Looper.getMainLooper())
    private val clients = CopyOnWriteArrayList<PrintWriter>()
    @Volatile private var server: ServerSocket? = null

    fun start() {
        Thread({
            while (true) {
                try {
                    ServerSocket(port, 4, InetAddress.getByName("127.0.0.1")).use { ss ->
                        server = ss
                        while (true) { val s = ss.accept(); Thread({ serve(s) }, "debug-client").apply { isDaemon = true; start() } }
                    }
                } catch (_: Exception) { Thread.sleep(5000) }
            }
        }, "debug-port").apply { isDaemon = true; start() }
    }

    // Called on the main thread (elevator/office calls, SYNC): a socket write there throws NetworkOnMainThreadException
    // (and a slow client would block the UI), so the lines go out on one writer thread, in order.
    private val writer = java.util.concurrent.Executors.newSingleThreadExecutor { r -> Thread(r, "debug-out").apply { isDaemon = true } }
    fun broadcast(line: String) {
        writer.execute { for (w in clients) synchronized(w) { w.print(line + "\n"); w.flush() } }
    }

    private fun serve(s: Socket) {
        s.use {
            val out = PrintWriter(s.getOutputStream(), false)
            clients += out
            try {
                val input = BufferedReader(InputStreamReader(s.getInputStream(), Charsets.UTF_8))
                while (true) {
                    val line = input.readLine()?.trim() ?: break
                    if (line.isEmpty()) continue
                    val task = FutureTask { handler(line) }
                    main.post(task)
                    val reply = try { task.get(10, TimeUnit.SECONDS) } catch (e: Exception) { listOf("ERROR|${e.javaClass.simpleName}") }
                    synchronized(out) { for (r in reply) out.print(r + "\n"); out.flush() }
                }
            } catch (_: Exception) {
            } finally { clients -= out }
        }
    }
}
