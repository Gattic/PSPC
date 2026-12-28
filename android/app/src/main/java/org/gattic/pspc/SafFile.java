package org.gattic.pspc;

import android.content.Context;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.system.Os;

import java.io.File;
import java.io.IOException;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * Exposes a SAF document to the native runtime through a short-lived symlink to
 * /proc/self/fd/N. The descriptor stays open for the lifetime of the Link, so the runtime can
 * open, seek and mmap the image with the original extension preserved.
 */
final class SafFile implements AutoCloseable {
    private static final AtomicInteger sCounter = new AtomicInteger();

    final String path;
    private final ParcelFileDescriptor pfd;
    private final File link;
    private boolean closed;

    private SafFile(String path, ParcelFileDescriptor pfd, File link) {
        this.path = path;
        this.pfd = pfd;
        this.link = link;
    }

    static SafFile open(Context context, Uri uri, String displayName) throws IOException {
        File dir = PspcEnv.contentDir(context);
        dir.mkdirs();
        String name = sanitize(displayName);
        if (name.isEmpty()) name = "game.iso";
        File link = new File(dir, "saf_" + sCounter.incrementAndGet() + "_" + name);
        if (link.exists()) link.delete();
        ParcelFileDescriptor pfd = context.getContentResolver().openFileDescriptor(uri, "r");
        if (pfd == null) throw new IOException("Cannot open document");
        try {
            Os.symlink("/proc/self/fd/" + pfd.getFd(), link.getAbsolutePath());
        } catch (Exception e) {
            pfd.close();
            throw new IOException("Cannot bridge document", e);
        }
        return new SafFile(link.getAbsolutePath(), pfd, link);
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
        link.delete();
        try {
            pfd.close();
        } catch (IOException ignored) {
        }
    }
}
