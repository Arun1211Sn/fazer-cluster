package com.sdv.fzcmonitor;

import android.app.Activity;
import android.content.Context;
import android.graphics.Color;
import android.graphics.Typeface;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.wifi.WifiManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.FileWriter;
import java.io.IOException;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/**
 * Receives and logs Fazer cluster telemetry.
 *
 * This exists because a plain socket is not enough on Android, and the two
 * reasons are worth stating since both cost us a bench session:
 *
 *  1. A wifi network with no internet is never validated, so the system keeps
 *     mobile data as default and routes the ESP32's subnet out of rmnet. The
 *     fix is to request the wifi network and bind this socket to it explicitly
 *     rather than trusting the default route.
 *  2. The wifi chipset filters broadcast and multicast frames for power saving
 *     unless something holds a MulticastLock, so a broadcast feed never arrives
 *     at all. The firmware now unicasts to whoever announces itself, but the
 *     lock is held anyway so the broadcast fallback also works.
 */
public class MainActivity extends Activity {
    private static final String TAG = "FzcMonitor";
    private static final int    DATA_PORT   = 7701;
    private static final int    CONFIG_PORT = 7702;
    private static final String ESP_ADDR    = "192.168.4.1";

    private TextView mBig, mDetail, mLog;
    private final Handler mUi = new Handler(Looper.getMainLooper());
    private volatile boolean mRunning;
    private Thread mRx;
    private WifiManager.MulticastLock mLock;
    private volatile Network mWifi;
    private FileWriter mCsv;

    private long mFrames, mBad, mLost, mLastSeq = -1;
    private long mWindowStart, mWindowFrames;
    private volatile double mRate;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Color.BLACK);
        root.setPadding(24, 24, 24, 24);

        mBig = new TextView(this);
        mBig.setTextColor(Color.WHITE);
        mBig.setTextSize(34);
        mBig.setTypeface(Typeface.MONOSPACE);
        mBig.setText("waiting for frames…");
        root.addView(mBig);

        mDetail = new TextView(this);
        mDetail.setTextColor(Color.rgb(140, 200, 255));
        mDetail.setTextSize(16);
        mDetail.setTypeface(Typeface.MONOSPACE);
        root.addView(mDetail);

        Button clear = new Button(this);
        clear.setText("clear log");
        clear.setOnClickListener(new View.OnClickListener() {
            @Override public void onClick(View v) { mLog.setText(""); }
        });
        root.addView(clear);

        ScrollView sc = new ScrollView(this);
        mLog = new TextView(this);
        mLog.setTextColor(Color.rgb(170, 170, 170));
        mLog.setTextSize(11);
        mLog.setTypeface(Typeface.MONOSPACE);
        sc.addView(mLog);
        root.addView(sc);

        setContentView(root);
        openCsv();
    }

    @Override protected void onResume() {
        super.onResume();
        WifiManager wm = (WifiManager)
                getApplicationContext().getSystemService(Context.WIFI_SERVICE);
        mLock = wm.createMulticastLock(TAG);
        mLock.setReferenceCounted(false);
        mLock.acquire();
        requestWifiNetwork();
        mRunning = true;
        mRx = new Thread(new Runnable() { @Override public void run() { receiveLoop(); } },
                         "fzc-rx");
        mRx.start();
    }

    @Override protected void onPause() {
        super.onPause();
        mRunning = false;
        if (mRx != null) mRx.interrupt();
        if (mLock != null && mLock.isHeld()) mLock.release();
    }

    /**
     * Ask for the wifi transport explicitly and keep the request for as long as
     * we are listening. Without this the system is free to prefer a network
     * that has internet, and will quietly move off the ESP32's AP.
     */
    private void requestWifiNetwork() {
        ConnectivityManager cm =
                (ConnectivityManager) getSystemService(Context.CONNECTIVITY_SERVICE);
        NetworkRequest req = new NetworkRequest.Builder()
                .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                .build();
        try {
            cm.requestNetwork(req, new ConnectivityManager.NetworkCallback() {
                @Override public void onAvailable(Network n) {
                    mWifi = n;
                    post("wifi network available: " + n);
                }
                @Override public void onLost(Network n) {
                    if (n.equals(mWifi)) { mWifi = null; post("wifi network lost"); }
                }
            });
        } catch (SecurityException e) {
            // Binding is an optimisation, not a requirement: when wifi is
            // already the default route (mobile data off) the unbound socket
            // works fine. Losing the binding should degrade the app, not kill
            // it - which is what it did before this catch existed.
            post("cannot request network (" + e.getMessage()
                 + "); falling back to the default route");
        }
    }

    private void receiveLoop() {
        DatagramSocket sock = null;
        long lastHello = 0;
        try {
            sock = new DatagramSocket(null);
            sock.setReuseAddress(true);
            sock.setBroadcast(true);
            sock.setSoTimeout(1000);
            sock.bind(new InetSocketAddress(DATA_PORT));

            byte[] buf = new byte[256];
            while (mRunning) {
                // Announce ourselves so the ESP32 unicasts to this address.
                // Repeated, because the firmware forgets a client that goes
                // quiet - that is what stops it transmitting to a phone that
                // has long since left.
                long now = System.currentTimeMillis();
                if (now - lastHello > 3000) {
                    lastHello = now;
                    sendHello();
                }

                DatagramPacket p = new DatagramPacket(buf, buf.length);
                try {
                    sock.receive(p);
                } catch (java.net.SocketTimeoutException te) {
                    continue;
                }
                onFrame(buf, p.getLength());
            }
        } catch (Exception e) {
            Log.e(TAG, "receive loop died", e);
            post("ERROR " + e);
        } finally {
            if (sock != null) sock.close();
        }
    }

    private void sendHello() {
        DatagramSocket s = null;
        try {
            s = new DatagramSocket();
            Network n = mWifi;
            if (n != null) {
                // Bind to the wifi network or this goes out of mobile data,
                // where nothing is listening.
                n.bindSocket(s);
            }
            byte[] msg = "HELLO".getBytes("US-ASCII");
            s.send(new DatagramPacket(msg, msg.length,
                    InetAddress.getByName(ESP_ADDR), CONFIG_PORT));
        } catch (Exception e) {
            Log.w(TAG, "hello failed: " + e);
        } finally {
            if (s != null) s.close();
        }
    }

    private void onFrame(byte[] buf, int len) {
        FzcFrame f = FzcFrame.parse(buf, len);
        if (f == null) { mBad++; return; }

        if (mLastSeq >= 0) {
            if (f.seq <= mLastSeq) return;            // stale or duplicate
            mLost += f.seq - mLastSeq - 1;
        }
        mLastSeq = f.seq;
        mFrames++;

        long now = System.currentTimeMillis();
        if (mWindowStart == 0) mWindowStart = now;
        mWindowFrames++;
        if (now - mWindowStart >= 1000) {
            mRate = mWindowFrames * 1000.0 / (now - mWindowStart);
            mWindowStart = now; mWindowFrames = 0;
        }

        writeCsv(f);
        render(f);
    }

    private void render(final FzcFrame f) {
        final String speed = f.speedValid()
                ? String.format(Locale.US, "%5.1f km/h", f.speedMps * 3.6f) : "  --- km/h";
        final String rpm = f.tachoValid()
                ? String.format(Locale.US, "%5d rpm", f.rpm) : "  --- rpm";
        final String fuel = f.fuelValid()
                ? String.format(Locale.US, "%4.1f L", f.fuelMl / 1000.0f) : " --- L";

        mUi.post(new Runnable() { @Override public void run() {
            mBig.setText(speed + "   " + rpm + "\ngear " + f.gearText() + "    " + fuel);
            mDetail.setText(String.format(Locale.US,
                    "seq=%d  odo=%.3f km  up=%.1fs  rx=%.1f/s  lost=%d  bad=%d\n[%s]",
                    f.seq, f.odoM / 1000.0, f.uptimeMs / 1000.0,
                    mRate, mLost, mBad, f.flagsText()));
            if (f.seq % 20 == 0) {
                mLog.append(f.csv() + "\n");
            }
        }});
    }

    private void openCsv() {
        try {
            File dir = getExternalFilesDir(null);
            String name = "fzc-" + new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US)
                    .format(new Date()) + ".csv";
            File out = new File(dir, name);
            mCsv = new FileWriter(out);
            mCsv.write("seq,uptime_ms,speed_mps,rpm,fuel_ml,gear,odo_m,flags\n");
            mCsv.flush();
            post("logging to " + out.getAbsolutePath());
        } catch (IOException e) {
            Log.e(TAG, "cannot open csv", e);
        }
    }

    private void writeCsv(FzcFrame f) {
        if (mCsv == null) return;
        try {
            mCsv.write(f.csv());
            mCsv.write('\n');
            if ((f.seq % 20) == 0) mCsv.flush();   // survive a kill, cheaply
        } catch (IOException e) {
            Log.w(TAG, "csv write failed", e);
        }
    }

    private void post(final String s) {
        Log.i(TAG, s);
        mUi.post(new Runnable() { @Override public void run() { mLog.append(s + "\n"); } });
    }
}
