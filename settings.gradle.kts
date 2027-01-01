// SPDX-License-Identifier: GPL-3.0-or-later

// The Android app's build (docs/building.md, "Building the APK"). scripts/build-apk.sh runs it:
// it first prepares what the app carries beside its own code.
pluginManagement {
    repositories {
        google()
        mavenCentral()
        gradlePluginPortal()
    }
}
dependencyResolutionManagement {
    repositoriesMode = RepositoriesMode.FAIL_ON_PROJECT_REPOS
    repositories {
        google()
        mavenCentral()
    }
}

rootProject.name = "iDroid"
include(":app", ":hidden-api")
project(":hidden-api").projectDir = file("app/hidden-api")
