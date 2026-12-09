// Top-level build file. Versions are pinned to a set that is known to work
// together: AGP 8.7 needs Gradle 8.9 or newer, and the Compose compiler plugin
// follows the Kotlin version.
plugins {
    id("com.android.application") version "8.7.3" apply false
    id("org.jetbrains.kotlin.android") version "2.0.21" apply false
    id("org.jetbrains.kotlin.plugin.compose") version "2.0.21" apply false
}
