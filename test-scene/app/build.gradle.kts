plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "dev.gak.framegen.testscene"
    compileSdk = 35

    defaultConfig {
        applicationId = "dev.gak.framegen.testscene"
        minSdk = 33
        targetSdk = 35
        versionCode = 6
        versionName = "0.1.5"
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    buildTypes {
        release {
            isMinifyEnabled = false
        }
    }
}
