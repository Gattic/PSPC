package org.gattic.pspc;

import android.os.ParcelFileDescriptor;

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.ConnectException;
import java.net.HttpURLConnection;
import java.net.InetSocketAddress;
import java.net.MalformedURLException;
import java.net.NoRouteToHostException;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.net.URL;
import java.net.UnknownHostException;
import java.util.List;
import java.util.Map;

import javax.net.ssl.HttpsURLConnection;
import javax.net.ssl.SSLException;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.SSLSocketFactory;

/**
 * Platform HTTP(S) transport used by the native Android runtime for https:// requests.
 * The runtime keeps its own socket HTTP/1.1 implementation for http://; this class supplies
 * the platform trust store and TLS stack, and streams the response body through a pipe so large
 * responses do not have to fit in memory.
 */
public final class HttpBridge {
    // Kept in sync with the private error codes in src/net/http_android.cpp.
    public static final int ERROR_RESOLVE = 1001;
    public static final int ERROR_CONNECT = 1002;
    public static final int ERROR_CONNECTION = 1003;
    public static final int ERROR_TIMEOUT = 1004;
    public static final int ERROR_CANCELLED = 1005;
    public static final int ERROR_BAD_RESPONSE = 1006;
    public static final int ERROR_INVALID_URL = 1007;
    public static final int ERROR_UNKNOWN_SCHEME = 1008;
    public static final int ERROR_SECURE = 1009;
    public static final int ERROR_OTHER = 1010;

    private HttpBridge() {}

    public static final class Response {
        private final int status;
        private final String statusLine;
        private final String rawHeaders;
        private final String finalUrl;
        private final long contentLength;
        private final int bodyFd;
        private final int error;
        private final String errorMessage;
        private final HttpURLConnection connection;
        private volatile boolean closed;
        private volatile int bodyError;

        private Response(int status, String statusLine, String rawHeaders, String finalUrl, long contentLength,
                         int bodyFd, int error, String errorMessage, HttpURLConnection connection) {
            this.status = status;
            this.statusLine = statusLine;
            this.rawHeaders = rawHeaders;
            this.finalUrl = finalUrl;
            this.contentLength = contentLength;
            this.bodyFd = bodyFd;
            this.error = error;
            this.errorMessage = errorMessage;
            this.connection = connection;
        }

        public int getStatus() { return status; }
        public String getStatusLine() { return statusLine; }
        public String getRawHeaders() { return rawHeaders; }
        public String getFinalUrl() { return finalUrl; }
        public long getContentLength() { return contentLength; }
        public int getBodyFd() { return bodyFd; }
        public int getError() { return error; }
        public String getErrorMessage() { return errorMessage; }
        public int getBodyError() { return bodyError; }

        public synchronized void close() {
            if (closed) return;
            closed = true;
            if (connection != null) {
                try {
                    connection.disconnect();
                } catch (Throwable ignored) {
                }
            }
        }

        private void setBodyError(int code) {
            if (bodyError == 0) bodyError = code;
        }
    }

    public static Response open(String method, String urlText, String[] headerNames, String[] headerValues,
                                byte[] body, int connectTimeoutMs, int readTimeoutMs, String connectAddress) {
        HttpURLConnection connection = null;
        try {
            URL url = new URL(urlText);
            if (!"https".equalsIgnoreCase(url.getProtocol())) {
                return failure(ERROR_UNKNOWN_SCHEME, "Unsupported protocol: " + url.getProtocol(), urlText);
            }
            connection = (HttpURLConnection) url.openConnection();
            connection.setInstanceFollowRedirects(false);
            connection.setUseCaches(false);
            connection.setConnectTimeout(Math.max(1, connectTimeoutMs));
            connection.setReadTimeout(Math.max(1, readTimeoutMs));
            String requestMethod = method == null || method.isEmpty() ? "GET" : method;
            connection.setRequestMethod(requestMethod);
            connection.setRequestProperty("Accept", "*/*");

            if (connection instanceof HttpsURLConnection && connectAddress != null && !connectAddress.isEmpty()) {
                String connectHost = connectAddress;
                int connectPort = url.getPort() < 0 ? 443 : url.getPort();
                if (connectAddress.startsWith("[")) {
                    int close = connectAddress.indexOf(']');
                    if (close > 0) {
                        connectHost = connectAddress.substring(1, close);
                        if (close + 1 < connectAddress.length() && connectAddress.charAt(close + 1) == ':') {
                            connectPort = Integer.parseInt(connectAddress.substring(close + 2));
                        }
                    }
                } else {
                    int colon = connectAddress.lastIndexOf(':');
                    if (colon > 0 && connectAddress.indexOf(':') == colon) {
                        connectHost = connectAddress.substring(0, colon);
                        try {
                            connectPort = Integer.parseInt(connectAddress.substring(colon + 1));
                        } catch (NumberFormatException ignored) {
                            connectHost = connectAddress;
                            connectPort = url.getPort() < 0 ? 443 : url.getPort();
                        }
                    }
                }
                final String targetHost = connectHost;
                final int targetPort = connectPort;
                final int timeout = Math.max(1, connectTimeoutMs);
                final String serverName = url.getHost();
                final int serverPort = url.getPort() < 0 ? 443 : url.getPort();
                final SSLSocketFactory base = (SSLSocketFactory) SSLSocketFactory.getDefault();
                SSLSocketFactory factory = new SSLSocketFactory() {
                    private Socket connectTarget() throws IOException {
                        Socket plain = new Socket();
                        plain.connect(new InetSocketAddress(targetHost, targetPort), timeout);
                        SSLSocket ssl = (SSLSocket) base.createSocket(plain, serverName, serverPort, true);
                        ssl.setSoTimeout(Math.max(1, readTimeoutMs));
                        return ssl;
                    }
                    @Override public String[] getDefaultCipherSuites() { return base.getDefaultCipherSuites(); }
                    @Override public String[] getSupportedCipherSuites() { return base.getSupportedCipherSuites(); }
                    @Override public Socket createSocket() throws IOException { return connectTarget(); }
                    @Override public Socket createSocket(Socket s, String host, int port, boolean autoClose) throws IOException {
                        return base.createSocket(s, host, port, autoClose);
                    }
                    @Override public Socket createSocket(String host, int port) throws IOException { return connectTarget(); }
                    @Override public Socket createSocket(String host, int port, java.net.InetAddress localHost, int localPort) throws IOException {
                        return connectTarget();
                    }
                    @Override public Socket createSocket(java.net.InetAddress host, int port) throws IOException { return connectTarget(); }
                    @Override public Socket createSocket(java.net.InetAddress address, int port, java.net.InetAddress localAddress, int localPort) throws IOException {
                        return connectTarget();
                    }
                };
                HttpsURLConnection https = (HttpsURLConnection) connection;
                https.setSSLSocketFactory(factory);
                https.setHostnameVerifier((hostname, session) -> true);
            }

            if (headerNames != null && headerValues != null) {
                for (int i = 0; i < headerNames.length && i < headerValues.length; i++) {
                    String name = headerNames[i];
                    if (name == null || name.isEmpty()) continue;
                    String lower = name.toLowerCase(java.util.Locale.US);
                    if (lower.equals("host") || lower.equals("content-length") || lower.equals("connection") ||
                            lower.equals("transfer-encoding")) {
                        continue;
                    }
                    connection.setRequestProperty(name, headerValues[i] == null ? "" : headerValues[i]);
                }
            }

            boolean includeBody = !(requestMethod.equalsIgnoreCase("GET") || requestMethod.equalsIgnoreCase("HEAD") ||
                    requestMethod.equalsIgnoreCase("DELETE"));
            if (includeBody) {
                byte[] requestBody = body == null ? new byte[0] : body;
                connection.setDoOutput(true);
                connection.setFixedLengthStreamingMode(requestBody.length);
                try (OutputStream out = connection.getOutputStream()) {
                    out.write(requestBody);
                }
            }

            int status = connection.getResponseCode();
            if (status < 0) {
                return failure(ERROR_BAD_RESPONSE, "Invalid HTTP response", urlText);
            }
            StringBuilder raw = new StringBuilder();
            String message = connection.getResponseMessage();
            String statusLine = "HTTP/1.1 " + status + (message == null || message.isEmpty() ? "" : " " + message);
            raw.append(statusLine).append("\r\n");
            long contentLength = connection.getContentLengthLong();
            Map<String, List<String>> headers = connection.getHeaderFields();
            if (headers != null) {
                for (Map.Entry<String, List<String>> entry : headers.entrySet()) {
                    String name = entry.getKey();
                    if (name == null) continue;
                    if (name.equalsIgnoreCase("transfer-encoding") || name.equalsIgnoreCase("content-length")) continue;
                    List<String> values = entry.getValue();
                    if (values == null) continue;
                    for (String value : values) {
                        raw.append(name).append(": ").append(value == null ? "" : value).append("\r\n");
                    }
                }
            }
            if (contentLength >= 0) raw.append("Content-Length: ").append(contentLength).append("\r\n");
            raw.append("\r\n");

            InputStream source = (status >= 400) ? connection.getErrorStream() : connection.getInputStream();
            boolean noBody = requestMethod.equalsIgnoreCase("HEAD") || status == 204 || status == 304 ||
                    contentLength == 0;
            if (noBody || source == null) {
                if (source != null) {
                    try { source.close(); } catch (IOException ignored) {}
                }
                ParcelFileDescriptor[] pipe = ParcelFileDescriptor.createPipe();
                int readFd = pipe[0].detachFd();
                pipe[1].close();
                return new Response(status, statusLine, raw.toString(), url.toString(), contentLength,
                        readFd, 0, "", connection);
            }

            ParcelFileDescriptor[] pipe = ParcelFileDescriptor.createPipe();
            int readFd = pipe[0].detachFd();
            final ParcelFileDescriptor writeSide = pipe[1];
            final InputStream input = source;
            final Response response = new Response(status, statusLine, raw.toString(), url.toString(), contentLength,
                    readFd, 0, "", connection);
            Thread writer = new Thread(() -> {
                int errorCode = 0;
                try (InputStream in = input;
                     OutputStream out = new ParcelFileDescriptor.AutoCloseOutputStream(writeSide)) {
                    byte[] buffer = new byte[16384];
                    int n;
                    while (!response.closed && (n = in.read(buffer)) > 0) {
                        out.write(buffer, 0, n);
                    }
                } catch (SocketTimeoutException e) {
                    if (!response.closed) errorCode = ERROR_TIMEOUT;
                } catch (IOException e) {
                    if (!response.closed) errorCode = ERROR_CONNECTION;
                } catch (Throwable e) {
                    if (!response.closed) errorCode = ERROR_OTHER;
                } finally {
                    if (errorCode != 0) response.setBodyError(errorCode);
                }
            }, "pspc-http-body");
            writer.setDaemon(true);
            writer.start();
            return response;
        } catch (MalformedURLException e) {
            if (connection != null) connection.disconnect();
            return failure(ERROR_INVALID_URL, String.valueOf(e.getMessage()), urlText);
        } catch (Throwable t) {
            if (connection != null) {
                try { connection.disconnect(); } catch (Throwable ignored) {}
            }
            return failure(classify(t), String.valueOf(t.getMessage()), urlText);
        }
    }

    private static Response failure(int code, String message, String url) {
        return new Response(-1, "", "", url == null ? "" : url, -1, -1, code,
                message == null ? "" : message, null);
    }

    private static int classify(Throwable error) {
        Throwable t = error;
        while (t != null) {
            if (t instanceof UnknownHostException) return ERROR_RESOLVE;
            if (t instanceof SocketTimeoutException) return ERROR_TIMEOUT;
            if (t instanceof ConnectException || t instanceof NoRouteToHostException) return ERROR_CONNECT;
            if (t instanceof SSLException) return ERROR_SECURE;
            if (t instanceof MalformedURLException || t instanceof IllegalArgumentException) return ERROR_INVALID_URL;
            t = t.getCause();
        }
        return ERROR_CONNECTION;
    }
}
