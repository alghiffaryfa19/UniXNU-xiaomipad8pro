import java.io.File
import java.util.Properties

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "org.unixnu.pianoboot"
    compileSdk = 35

    defaultConfig {
        applicationId = "org.unixnu.pianoboot"
        minSdk = 34
        targetSdk = 35
        versionCode = 1
        versionName = "1.0"
    }

    // Local release key, never committed: passwords live in private/android-signing/pianoboot.properties
    // Override its location with PIANOBOOT_SIGNING_PROPERTIES. Without it the release APK is unsigned.
    signingConfigs {
        create("release") {
            val props = Properties()
            val f = providers.environmentVariable("PIANOBOOT_SIGNING_PROPERTIES").orNull?.let(::File)
                ?: rootProject.file("../../../private/android-signing/pianoboot.properties")
            if (f.isFile) {
                f.inputStream().use { props.load(it) }
                storeFile = File(props.getProperty("storeFile"))
                storePassword = props.getProperty("storePassword")
                keyAlias = props.getProperty("keyAlias")
                keyPassword = props.getProperty("keyPassword")
            }
        }
    }

    buildTypes {
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName("release")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions {
        jvmTarget = "17"
    }
    testOptions {
        unitTests.isIncludeAndroidResources = false
    }
}

dependencies {
    testImplementation("junit:junit:4.13.2")
}
