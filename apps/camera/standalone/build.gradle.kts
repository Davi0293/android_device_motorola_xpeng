plugins {
    alias(libs.plugins.android.application) apply false
    // pins the Kotlin Gradle plugin (AGP 9's built-in Kotlin uses the KGP on the classpath)
    alias(libs.plugins.kotlin.android) apply false
    alias(libs.plugins.kotlin.compose) apply false
}
