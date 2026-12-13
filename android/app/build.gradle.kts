plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
    id("org.jetbrains.kotlin.plugin.compose")
}

android {
    namespace = "com.homepanel.tab"
    compileSdk = 36
    defaultConfig {
        applicationId = "com.homepanel.tab"
        minSdk = 29          // Galaxy Tab A7 (SM-T500) runs Android 10
        targetSdk = 35
        // The build time: every build is newer than the one before, which the wireless update needs (AppUpdate).
        // versionCode: minutes since 1970 (far below Android's limit). The name is the project's version, the same file
        // as the P4 panel's firmware (VERSION at the repository root, MAJOR.MINOR.PATCH).
        versionCode = (System.currentTimeMillis() / 60_000).toInt()
        versionName = rootProject.file("../VERSION").readText().trim()
            .also { require(Regex("""\d+\.\d+\.\d+""").matches(it)) { "VERSION: $it" } }
        // The app's own codecs (src/main/cpp): ARM tablets only.
        ndk { abiFilters += listOf("arm64-v8a", "armeabi-v7a") }
    }
    ndkVersion = "27.3.13750724"
    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }
    buildTypes {
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName("debug")   // sideloaded on the home's own tablets only
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
    buildFeatures { compose = true }
    testOptions { unitTests.isReturnDefaultValues = true }
}

dependencies {
    val bom = platform("androidx.compose:compose-bom:2025.05.01")
    implementation(bom)
    implementation("androidx.compose.ui:ui")
    implementation("androidx.compose.foundation:foundation")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.activity:activity-compose:1.10.1")
    implementation("androidx.core:core-ktx:1.16.0")
    implementation("androidx.lifecycle:lifecycle-runtime-compose:2.9.0")
    implementation("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.10.2")
    testImplementation("junit:junit:4.13.2")
    testImplementation("org.json:json:20240303")
}
