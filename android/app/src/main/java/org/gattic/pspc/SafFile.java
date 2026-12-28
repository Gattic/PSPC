package org.gattic.pspc;

import android.content.Context;
import android.net.Uri;
import android.os.ParcelFileDescriptor;

import java.io.File;
import java.io.IOException;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Keeps a SAF document open and hands its descriptor to the native runtime. The path is a
 * synthetic display path (carrying the original extension) because Android's scoped storage
 * rejects reopening document descriptors through /proc/self/fd symlinks.
 */
final class SafFile implements AutoCloseable {
    private static final AtomicInteger sCounter = new AtomicInteger();

    final String path;
    final int fd;
    private final ParcelFileDescriptor pfd;
    private boolean closed;

    private SafFile(String path, ParcelFileDescriptor pfd, int fd) {
        this.path = path;
        this.pfd = pfd;
        this.fd = fd;
    }

    static SafFile open(Context context, Uri uri, String displayName) throws IOException {
        String name = sanitize(displayName);
        if (name.isEmpty()) name = "game.iso";
        ParcelFileDescriptor pfd = context.getContentResolver().openFileDescriptor(uri, "r");
        if (pfd == null) throw new IOException("Cannot open document");
        File dir = PspcEnv.contentDir(context);
        dir.mkdirs();
        File virtual = new File(dir,
                "saf_" + android.os.Process.myPid() + "_" + sCounter.incrementAndGet() + "_" + name);
        return new SafFile(virtual.getAbsolutePath(), pfd, pfd.getFd());
    }

    private static String sanitize(String name) {
        if (name == null) return "";
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < name.length(); i++) {
            char c = name.charAt(i);
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '-') out.append(c);
        }
        return out.toString();
    }

    @Override
    public void close() {
        if (closed) return;
        closed = true;
        try {
            pfd.close();
        } catch (IOException ignored) {
        }
    }
}
