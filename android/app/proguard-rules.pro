# JNI entry points and the GameEntry constructor are looked up by name.
-keep class org.gattic.pspc.GameEntry { <init>(java.lang.String, java.lang.String, java.lang.String, long); }
-keep class org.gattic.pspc.NativeBridge { *; }
