package org.gattic.pspc;

import android.net.Uri;

/** One playable PSP image shown in the library. */
public final class GameEntry {
    public final String path;       // direct filesystem path, or null for a SAF document
    public final Uri uri;           // SAF document URI, or null for a direct path
    public final long size;
    public String title;
    public String id;
    public final String sourceName; // SAF display name, when uri != null

    // Called from JNI: constructor signature must stay (String,String,String,long)V.
    public GameEntry(String path, String title, String id, long size) {
        this.path = path;
        this.uri = null;
        this.title = title == null ? "" : title;
        this.id = id == null ? "" : id;
        this.size = size;
        this.sourceName = null;
    }

    public GameEntry(Uri uri, String title, long size) {
        this.path = null;
        this.uri = uri;
        this.title = title == null ? "" : title;
        this.id = "";
        this.size = size;
        this.sourceName = title;
    }

    public String key() {
        return uri != null ? uri.toString() : path;
    }
}
