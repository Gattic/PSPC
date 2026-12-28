package org.gattic.pspc;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.util.Log;
import android.os.Handler;
import android.os.Looper;
import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.widget.BaseAdapter;
import android.widget.ImageView;
import android.widget.TextView;

import java.io.File;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ExecutorService;

/** Library rows with lazily loaded icons and SAF metadata. */
final class GameAdapter extends BaseAdapter {
    private final Context context;
    private final LayoutInflater inflater;
    private final ExecutorService executor;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final List<GameEntry> games = new ArrayList<>();
    private final java.util.Map<String, Bitmap> icons = new ConcurrentHashMap<>();
    private final Set<String> loading = ConcurrentHashMap.newKeySet();
    private final Set<String> attempted = ConcurrentHashMap.newKeySet();

    GameAdapter(Context context, ExecutorService executor) {
        this.context = context;
        this.inflater = LayoutInflater.from(context);
        this.executor = executor;
    }

    void setGames(List<GameEntry> entries) {
        games.clear();
        games.addAll(entries);
        notifyDataSetChanged();
    }

    @Override
    public int getCount() {
        return games.size();
    }

    @Override
    public GameEntry getItem(int position) {
        return games.get(position);
    }

    @Override
    public long getItemId(int position) {
        return position;
    }

    @Override
    public View getView(int position, View convertView, ViewGroup parent) {
        View view = convertView;
        if (view == null) view = inflater.inflate(R.layout.item_game, parent, false);
        GameEntry entry = getItem(position);
        TextView title = view.findViewById(R.id.title);
        TextView details = view.findViewById(R.id.details);
        TextView source = view.findViewById(R.id.source);
        ImageView icon = view.findViewById(R.id.icon);

        String label = entry.title == null || entry.title.isEmpty() ? fallbackTitle(entry) : entry.title;
        title.setText(label);
        String size = formatSize(entry.size);
        details.setText(entry.id == null || entry.id.isEmpty() ? size : entry.id + "  ·  " + size);
        if (entry.uri != null) {
            source.setText("Chosen folder  ·  " + entry.sourceName);
        } else {
            File folder = entry.path == null ? null : new File(entry.path).getParentFile();
            source.setText(folder == null ? entry.path : folder.getAbsolutePath());
        }

        Bitmap cached = icons.get(entry.key());
        if (cached != null) {
            icon.setImageBitmap(cached);
        } else {
            icon.setImageResource(R.mipmap.ic_launcher);
            icon.setAlpha(0.35f);
            requestIcon(entry);
        }
        if (cached != null) icon.setAlpha(1f);
        return view;
    }

    private static String fallbackTitle(GameEntry entry) {
        String name = entry.path != null ? new File(entry.path).getName() : entry.sourceName;
        if (name == null) return "Game";
        int dot = name.lastIndexOf('.');
        return dot > 0 ? name.substring(0, dot) : name;
    }

    private void requestIcon(GameEntry entry) {
        String key = entry.key();
        if (key == null || !loading.add(key)) return;
        if (!attempted.add(key)) {
            loading.remove(key);
            return;
        }
        executor.execute(() -> {
            Bitmap bitmap = null;
            try {
                if (entry.uri != null) {
                    try (SafFile link = SafFile.open(context, entry.uri, entry.sourceName)) {
                        GameEntry described = NativeBridge.nativeDescribeGameFd(link.fd, entry.sourceName);
                        if (described != null) {
                            if (described.title != null && !described.title.isEmpty()) entry.title = described.title;
                            if (described.id != null && !described.id.isEmpty()) entry.id = described.id;
                        }
                        byte[] bytes = NativeBridge.nativeReadIconFd(link.fd, entry.sourceName);
                        if (bytes != null && bytes.length > 0)
                            bitmap = BitmapFactory.decodeByteArray(bytes, 0, bytes.length);
                    }
                } else if (entry.path != null) {
                    byte[] bytes = NativeBridge.nativeReadIcon(entry.path);
                    if (bytes != null && bytes.length > 0)
                        bitmap = BitmapFactory.decodeByteArray(bytes, 0, bytes.length);
                }
            } catch (Exception e) {
                Log.w("PSPC", "Game metadata load failed: " + entry.sourceName, e);
            }
            final Bitmap result = bitmap;
            main.post(() -> {
                loading.remove(key);
                if (result != null) icons.put(key, result);
                notifyDataSetChanged();
            });
        });
    }

    private static String formatSize(long bytes) {
        if (bytes <= 0) return "";
        double mb = bytes / (1024.0 * 1024.0);
        if (mb >= 1024.0) return String.format(Locale.US, "%.2f GB", mb / 1024.0);
        return String.format(Locale.US, "%.0f MB", mb);
    }
}
