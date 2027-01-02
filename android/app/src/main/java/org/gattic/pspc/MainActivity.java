package org.gattic.pspc;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.graphics.Color;
import android.net.Uri;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.text.InputType;
import android.view.View;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** Game library and settings entry point. */
public class MainActivity extends Activity {
    private static final int REQ_FOLDER = 1001;
    private static final String[] GAME_EXTENSIONS = {".iso", ".cso", ".zso", ".dax", ".jso", ".pbp", ".prx", ".elf"};

    private final ExecutorService executor = Executors.newSingleThreadExecutor();
    private final List<GameEntry> games = new ArrayList<>();
    private ListView listView;
    private View emptyView;
    private TextView summary;
    private TextView footer;
    private GameAdapter adapter;
    private volatile boolean scanning;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_main);
        NativeBridge.ensureInit(this);

        listView = findViewById(R.id.gameList);
        emptyView = findViewById(R.id.emptyView);
        summary = findViewById(R.id.summary);
        footer = findViewById(R.id.footer);
        adapter = new GameAdapter(this, executor);
        listView.setAdapter(adapter);
        listView.setEmptyView(emptyView);
        listView.setOnItemClickListener((parent, view, position, id) -> openGame(adapter.getItem(position)));

        findViewById(R.id.buttonRefresh).setOnClickListener(v -> refresh());
        findViewById(R.id.buttonSettings).setOnClickListener(v -> showSettings());
        findViewById(R.id.buttonAddFolder).setOnClickListener(v -> pickFolder());
        refresh();
        maybePromptCrashReporting();
    }

    @Override
    protected void onResume() {
        super.onResume();
        CrashUploader.uploadAsync(this, executor);
    }

    private void maybePromptCrashReporting() {
        if (PspcEnv.crashAsked(this)) return;
        final SharedPreferences prefs = PspcEnv.prefs(this);
        String host = endpointHost(PspcEnv.crashEndpoint(this));
        String message = "If PSPC crashes, it can save a report with the crash call stack, what the game and runtime "
                + "were doing, your OS, graphics backend, hardware details and recent log messages";
        if (!host.isEmpty()) message += ", and send it to the PSPC crash collector at " + host;
        else message += " and keep it on this device for your review";
        message += ". Game files, saves and screenshots are not included. You can turn this off any time in Settings.";
        AlertDialog dialog = new AlertDialog.Builder(this)
                .setTitle("Help improve PSPC by sharing crash reports?")
                .setMessage(message)
                .setPositiveButton("Enable", (d, which) -> {
                    prefs.edit().putBoolean(PspcEnv.KEY_CRASH_REPORTS, true)
                            .putBoolean(PspcEnv.KEY_CRASH_ASKED, true).apply();
                    CrashUploader.uploadAsync(this, executor);
                })
                .setNegativeButton("No thanks", (d, which) -> declineCrashPrompt(prefs))
                .setOnCancelListener(d -> declineCrashPrompt(prefs))
                .create();
        dialog.setOnShowListener(d -> {
            dialog.getButton(AlertDialog.BUTTON_POSITIVE).setAllCaps(false);
            dialog.getButton(AlertDialog.BUTTON_NEGATIVE).setAllCaps(false);
        });
        dialog.show();
    }

    private void declineCrashPrompt(SharedPreferences prefs) {
        prefs.edit().putBoolean(PspcEnv.KEY_CRASH_REPORTS, false)
                .putBoolean(PspcEnv.KEY_CRASH_ASKED, true).apply();
        CrashUploader.clearQueue(this);
    }

    private static String endpointHost(String endpoint) {
        if (endpoint == null || endpoint.isEmpty()) return "";
        int start = endpoint.indexOf("://");
        start = start < 0 ? 0 : start + 3;
        int end = endpoint.length();
        for (char c : new char[]{'/', '?', '#'}) {
            int at = endpoint.indexOf(c, start);
            if (at >= 0 && at < end) end = at;
        }
        String host = endpoint.substring(start, end);
        int at = host.lastIndexOf('@');
        return at >= 0 ? host.substring(at + 1) : host;
    }

    private void pickFolder() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
        try {
            startActivityForResult(intent, REQ_FOLDER);
        } catch (Exception e) {
            Toast.makeText(this, "No document picker available", Toast.LENGTH_LONG).show();
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode != REQ_FOLDER || resultCode != RESULT_OK || data == null) return;
        Uri uri = data.getData();
        if (uri == null) return;
        try {
            getContentResolver().takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION);
        } catch (SecurityException ignored) {
            // Some providers do not offer persistable grants; keep the URI for this session.
        }
        PspcEnv.prefs(this).edit().putString(PspcEnv.KEY_FOLDER_URI, uri.toString()).apply();
        refresh();
    }

    private void refresh() {
        if (scanning) return;
        scanning = true;
        summary.setText("Scanning games…");
        final File gamesDir = PspcEnv.gamesDir(this);
        final String tree = PspcEnv.folderUri(this);
        executor.execute(() -> {
            PspcEnv.ensureAssets(this);
            NativeBridge.ensureInit(this);
            List<GameEntry> found = new ArrayList<>();
            Set<String> seen = new HashSet<>();
            try {
                GameEntry[] nativeEntries = NativeBridge.nativeScanGames(gamesDir.getAbsolutePath());
                if (nativeEntries != null) {
                    for (GameEntry entry : nativeEntries) {
                        if (entry.path != null && seen.add(entry.key())) found.add(entry);
                    }
                }
            } catch (Exception ignored) {
            }
            if (!tree.isEmpty()) {
                try {
                    for (GameEntry entry : scanTree(Uri.parse(tree))) {
                        if (entry.uri != null && seen.add(entry.key())) found.add(entry);
                    }
                } catch (Exception e) {
                    // Keep the direct folder working when a provider grant was revoked.
                }
            }
            Collections.sort(found, (a, b) -> {
                String ta = a.title == null ? "" : a.title;
                String tb = b.title == null ? "" : b.title;
                return String.CASE_INSENSITIVE_ORDER.compare(ta, tb);
            });
            runOnUiThread(() -> {
                scanning = false;
                games.clear();
                games.addAll(found);
                adapter.setGames(games);
                summary.setText(String.format(Locale.US, "%d %s", games.size(), games.size() == 1 ? "game" : "games"));
                updateFooter(gamesDir, tree);
            });
        });
    }

    private void updateFooter(File gamesDir, String tree) {
        String text = "Games folder: " + gamesDir.getAbsolutePath();
        if (!tree.isEmpty()) text += "\nFolder picker: active";
        footer.setText(text);
    }

    private List<GameEntry> scanTree(Uri treeUri) {
        List<GameEntry> out = new ArrayList<>();
        final String rootId;
        try {
            rootId = DocumentsContract.getTreeDocumentId(treeUri);
        } catch (Exception e) {
            return out;
        }
        scanTreeDir(treeUri, rootId, 0, out);
        return out;
    }

    private void scanTreeDir(Uri treeUri, String documentId, int depth, List<GameEntry> out) {
        if (depth > 3) return;
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, documentId);
        String[] cols = {
                DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                DocumentsContract.Document.COLUMN_MIME_TYPE,
                DocumentsContract.Document.COLUMN_SIZE,
        };
        try (Cursor cursor = getContentResolver().query(children, cols, null, null, null)) {
            if (cursor == null) return;
            while (cursor.moveToNext()) {
                String id = cursor.getString(0);
                String name = cursor.getString(1);
                String mime = cursor.getString(2);
                long size = cursor.isNull(3) ? 0 : cursor.getLong(3);
                if (id == null || name == null) continue;
                if (DocumentsContract.Document.MIME_TYPE_DIR.equals(mime)) {
                    if (depth < 3) scanTreeDir(treeUri, id, depth + 1, out);
                    continue;
                }
                String lower = name.toLowerCase(Locale.US);
                boolean allowed = false;
                for (String ext : GAME_EXTENSIONS) {
                    if (lower.endsWith(ext)) {
                        allowed = true;
                        break;
                    }
                }
                if (!allowed) continue;
                if (depth > 0 && (lower.endsWith(".prx") || lower.endsWith(".elf"))) continue;
                Uri doc = DocumentsContract.buildDocumentUriUsingTree(treeUri, id);
                out.add(new GameEntry(doc, name, size));
            }
        } catch (SecurityException ignored) {
        }
    }

    private void openGame(GameEntry entry) {
        if (entry.path == null && entry.uri == null) return;
        Intent intent = new Intent(this, EmulatorActivity.class);
        if (entry.path != null) intent.putExtra(EmulatorActivity.EXTRA_PATH, entry.path);
        else {
            intent.putExtra(EmulatorActivity.EXTRA_URI, entry.uri.toString());
            intent.putExtra(EmulatorActivity.EXTRA_NAME, entry.sourceName);
        }
        startActivity(intent);
    }

    private void showBugReportDialog() {
        if (!PspcEnv.crashReports(this)) {
            Toast.makeText(this, "Turn on Send crash reports and save Settings to send a bug report.",
                    Toast.LENGTH_LONG).show();
            return;
        }
        final EditText input = new EditText(this);
        input.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE);
        input.setMinLines(5);
        input.setMaxLines(10);
        input.setHint("Describe the bug and what you expected to happen");
        int pad = dp(12);
        input.setPadding(pad, pad, pad, pad);
        AlertDialog dialog = new AlertDialog.Builder(this)
                .setTitle("Report a bug")
                .setMessage("Your description is sent with the same environment details as a crash report "
                        + "(no call stack). Do not include passwords or personal information.")
                .setView(input)
                .setPositiveButton("Send", null)
                .setNegativeButton("Cancel", null)
                .create();
        dialog.setOnShowListener(d -> {
            Button send = dialog.getButton(AlertDialog.BUTTON_POSITIVE);
            send.setAllCaps(false);
            dialog.getButton(AlertDialog.BUTTON_NEGATIVE).setAllCaps(false);
            send.setOnClickListener(v -> {
                String id = BugReporter.write(this, input.getText().toString());
                if (id == null) {
                    Toast.makeText(this, "Enter a description first.", Toast.LENGTH_SHORT).show();
                    return;
                }
                CrashUploader.uploadAsync(this, executor);
                Toast.makeText(this, PspcEnv.crashEndpointNormalized(this).isEmpty()
                        ? "Bug report saved on this device." : "Bug report sent.", Toast.LENGTH_SHORT).show();
                dialog.dismiss();
            });
        });
        dialog.show();
    }

    private void showSettings() {
        SharedPreferences prefs = PspcEnv.prefs(this);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(20);
        root.setPadding(pad, pad / 2, pad, pad / 2);

        TextView volumeLabel = new TextView(this);
        volumeLabel.setTextSize(15);
        volumeLabel.setTextColor(Color.WHITE);
        final int initialVolume = PspcEnv.volume(this);
        volumeLabel.setText("Volume: " + initialVolume + "%");
        root.addView(volumeLabel);

        SeekBar volume = new SeekBar(this);
        volume.setMax(100);
        volume.setProgress(initialVolume);
        volume.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar seekBar, int value, boolean fromUser) {
                volumeLabel.setText("Volume: " + value + "%");
            }
            @Override public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override public void onStopTrackingTouch(SeekBar seekBar) {}
        });
        root.addView(volume);

        CheckBox touch = new CheckBox(this);
        touch.setText("Show touch controls");
        touch.setTextColor(Color.WHITE);
        touch.setChecked(PspcEnv.touchControls(this));
        root.addView(touch);

        CheckBox network = new CheckBox(this);
        network.setText("Enable networking");
        network.setTextColor(Color.WHITE);
        network.setChecked(PspcEnv.network(this));
        root.addView(network);

        CheckBox crash = new CheckBox(this);
        crash.setText("Send crash reports");
        crash.setTextColor(Color.WHITE);
        crash.setChecked(PspcEnv.crashReports(this));
        root.addView(crash);
        TextView crashNote = new TextView(this);
        String crashHost = endpointHost(PspcEnv.crashEndpoint(this));
        crashNote.setText("Crash reports include a call stack, what the game and runtime were doing, your OS, graphics "
                + "backend, hardware details and recent log messages; no game files, saves or screenshots. "
                + (crashHost.isEmpty() ? "Reports stay on this device until a collector endpoint is configured. "
                : "Reports are sent over HTTPS to the PSPC crash collector at " + crashHost + ". ")
                + "Turning this off clears queued reports.");
        crashNote.setTextSize(12);
        crashNote.setTextColor(Color.LTGRAY);
        root.addView(crashNote);

        Button reportBug = new Button(this);
        reportBug.setText("Report a bug...");
        root.addView(reportBug);
        reportBug.setOnClickListener(v -> showBugReportDialog());

        EditText adhoc = addField(root, "Ad hoc server (host or host:port)", PspcEnv.getString(this, PspcEnv.KEY_ADHOC, "localhost"), false);
        EditText firmware = addField(root, "Firmware version reported to games", PspcEnv.getString(this, PspcEnv.KEY_FIRMWARE, "6.60"), false);
        EditText npServer = addField(root, "PSPC Network server (https://… or http://…, optional)",
                PspcEnv.getString(this, PspcEnv.KEY_NP_SERVER, ""), false);
        EditText npId = addField(root, "PSPC Network online ID (optional)", PspcEnv.getString(this, PspcEnv.KEY_NP_ID, ""), false);
        EditText npPassword = addField(root, "PSPC Network password (not saved)", "", false);
        npPassword.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD);

        final TextView npStatus = new TextView(this);
        npStatus.setTextSize(12);
        npStatus.setTextColor(Color.LTGRAY);
        npStatus.setPadding(0, dp(6), 0, 0);
        root.addView(npStatus);
        refreshNpStatus(npStatus, prefs);

        final Button npSignIn = new Button(this);
        npSignIn.setText("Sign in");
        root.addView(npSignIn);
        final Button npRegister = new Button(this);
        npRegister.setText("Register");
        root.addView(npRegister);
        final Button npSignOut = new Button(this);
        npSignOut.setText("Sign out");
        root.addView(npSignOut);
        npSignIn.setOnClickListener(v -> runNpAccount(false, npServer, npId, npPassword, npStatus, npSignIn, npRegister, prefs));
        npRegister.setOnClickListener(v -> runNpAccount(true, npServer, npId, npPassword, npStatus, npSignIn, npRegister, prefs));
        npSignOut.setOnClickListener(v -> {
            String server = PspcEnv.npServer(this);
            String token = PspcEnv.npToken(this);
            prefs.edit().remove(PspcEnv.KEY_NP_TOKEN).apply();
            npPassword.setText("");
            refreshNpStatus(npStatus, prefs);
            Toast.makeText(this, "Signed out", Toast.LENGTH_SHORT).show();
            if (!server.isEmpty() && !token.isEmpty()) {
                executor.execute(() -> NativeBridge.nativeNpSignOut(server, token));
            }
        });

        final Button forget = PspcEnv.folderUri(this).isEmpty() ? null : new Button(this);
        if (forget != null) {
            forget.setText("Forget chosen folder");
            root.addView(forget);
        }

        TextView note = new TextView(this);
        note.setText("Games folder path is shown at the bottom of the library. Native (AOT) code is not built on Android; games run in the interpreter.");
        note.setTextSize(12);
        note.setTextColor(Color.LTGRAY);
        note.setPadding(0, dp(8), 0, 0);
        root.addView(note);

        ScrollView scroll = new ScrollView(this);
        scroll.addView(root);
        AlertDialog dialog = new AlertDialog.Builder(this)
                .setTitle("Settings")
                .setView(scroll)
                .setPositiveButton("Save", null)
                .setNegativeButton("Cancel", null)
                .create();
        dialog.setOnShowListener(d -> {
            Button save = dialog.getButton(AlertDialog.BUTTON_POSITIVE);
            save.setOnClickListener(v -> {
                String fw = firmware.getText().toString().trim();
                if (PspcEnv.parseFirmware(fw, -1) < 0) {
                    Toast.makeText(this, "Firmware must look like 6.60", Toast.LENGTH_SHORT).show();
                    return;
                }
                boolean crashEnabled = crash.isChecked();
                String newNpServer = PspcEnv.normalizeNpServer(npServer.getText().toString());
                String newNpId = npId.getText().toString().trim();
                String oldNpServer = PspcEnv.normalizeNpServer(PspcEnv.getString(this, PspcEnv.KEY_NP_SERVER, ""));
                String oldNpId = PspcEnv.getString(this, PspcEnv.KEY_NP_ID, "").trim();
                SharedPreferences.Editor edit = prefs.edit()
                        .putInt(PspcEnv.KEY_VOLUME, volume.getProgress())
                        .putBoolean(PspcEnv.KEY_TOUCH, touch.isChecked())
                        .putBoolean(PspcEnv.KEY_NETWORK, network.isChecked())
                        .putBoolean(PspcEnv.KEY_CRASH_REPORTS, crashEnabled)
                        .putBoolean(PspcEnv.KEY_CRASH_ASKED, true)
                        .putString(PspcEnv.KEY_ADHOC, adhoc.getText().toString().trim())
                        .putString(PspcEnv.KEY_FIRMWARE, fw)
                        .putString(PspcEnv.KEY_NP_SERVER, newNpServer)
                        .putString(PspcEnv.KEY_NP_ID, newNpId);
                if (!newNpServer.equals(oldNpServer) || !newNpId.equals(oldNpId)) edit.remove(PspcEnv.KEY_NP_TOKEN);
                edit.apply();
                if (crashEnabled) CrashUploader.uploadAsync(this, executor);
                else CrashUploader.clearQueue(this);
                dialog.dismiss();
            });
        });
        dialog.show();
        if (forget != null) {
            forget.setOnClickListener(v -> {
                prefs.edit().remove(PspcEnv.KEY_FOLDER_URI).apply();
                Toast.makeText(this, "Chosen folder removed", Toast.LENGTH_SHORT).show();
                dialog.dismiss();
                refresh();
            });
        }
    }

    private void refreshNpStatus(TextView status, SharedPreferences prefs) {
        String token = PspcEnv.npToken(this);
        if (token.isEmpty()) {
            String server = PspcEnv.normalizeNpServer(PspcEnv.getString(this, PspcEnv.KEY_NP_SERVER, ""));
            status.setText(server.isEmpty() ? "PSPC Network: not configured."
                    : "PSPC Network: not signed in.");
        } else {
            status.setText("PSPC Network: signed in as " + PspcEnv.npOnlineId(this) + " on " + PspcEnv.npServer(this) + ".");
        }
    }

    private void runNpAccount(boolean create, EditText npServer, EditText npId, EditText npPassword,
                              TextView npStatus, Button npSignIn, Button npRegister, SharedPreferences prefs) {
        String server = PspcEnv.normalizeNpServer(npServer.getText().toString());
        String id = npId.getText().toString().trim();
        String password = npPassword.getText().toString();
        if (server.isEmpty() || id.isEmpty() || password.isEmpty()) {
            Toast.makeText(this, "Enter the server, your online ID and your password.", Toast.LENGTH_SHORT).show();
            return;
        }
        npSignIn.setEnabled(false);
        npRegister.setEnabled(false);
        npStatus.setText(create ? "Creating account…" : "Signing in…");
        executor.execute(() -> {
            String[] result = NativeBridge.nativeNpAccount(server, id, password, create);
            runOnUiThread(() -> {
                npSignIn.setEnabled(true);
                npRegister.setEnabled(true);
                if (result == null || result.length < 5 || !"1".equals(result[0])) {
                    String message = result != null && result.length > 1 && result[1] != null && !result[1].isEmpty()
                            ? result[1] : (create ? "Could not create the account." : "Could not sign in.");
                    npStatus.setText(message);
                    Toast.makeText(this, message, Toast.LENGTH_LONG).show();
                    return;
                }
                String signedServer = result[2] == null ? server : result[2];
                String signedId = result[3] == null ? id : result[3];
                String token = result[4] == null ? "" : result[4];
                prefs.edit()
                        .putString(PspcEnv.KEY_NP_SERVER, signedServer)
                        .putString(PspcEnv.KEY_NP_ID, signedId)
                        .putString(PspcEnv.KEY_NP_TOKEN, token)
                        .apply();
                npServer.setText(signedServer);
                npId.setText(signedId);
                npPassword.setText("");
                refreshNpStatus(npStatus, prefs);
                Toast.makeText(this, create ? "Account created and signed in as " + signedId
                        : "Signed in as " + signedId, Toast.LENGTH_SHORT).show();
            });
        });
    }

    private EditText addField(LinearLayout parent, String hint, String value, boolean numeric) {
        TextView label = new TextView(this);
        label.setText(hint);
        label.setTextSize(13);
        label.setTextColor(Color.LTGRAY);
        label.setPadding(0, dp(10), 0, 0);
        parent.addView(label);
        EditText field = new EditText(this);
        field.setHint(hint);
        field.setText(value == null ? "" : value);
        field.setSingleLine(true);
        field.setTextColor(Color.WHITE);
        field.setHintTextColor(Color.GRAY);
        if (numeric) field.setInputType(InputType.TYPE_CLASS_NUMBER);
        parent.addView(field);
        return field;
    }

    private int dp(int value) {
        return (int) (value * getResources().getDisplayMetrics().density + 0.5f);
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        executor.shutdownNow();
    }
}
