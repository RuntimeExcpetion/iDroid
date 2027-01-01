# SPDX-License-Identifier: GPL-3.0-or-later

# Only libraries are shrunk. The app's own Java stays whole: classes are started by name from
# app_process and the manifest, and tests and logs name them.
-keep class dev.idroid.panel.* { *; }
-keep class rikka.** { *; }
-keep class moe.shizuku.** { *; }
-keep class org.lsposed.hiddenapibypass.** { *; }

# Names stay, so that a crash in a log can be read without a mapping file.
-dontobfuscate
-keepattributes SourceFile,LineNumberTable

# app/hidden-api, compiled against and never packed.
-dontwarn android.**,dalvik.system.**
