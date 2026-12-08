import java.util.Properties

plugins {
    id("com.android.application")
    // The Flutter Gradle Plugin must be applied after the Android and Kotlin Gradle plugins.
    id("dev.flutter.flutter-gradle-plugin")
}

// The release key is named in android/key.properties, which stays out of
// git (see android/.gitignore). Without that file, release builds are
// signed with the debug key, so `flutter run --release` still works.
val keyProperties = Properties()
val keyPropertiesFile = rootProject.file("key.properties")
if (keyPropertiesFile.exists()) {
    keyPropertiesFile.inputStream().use { keyProperties.load(it) }
}

android {
    namespace = "com.pc1500.pc1500_ble"
    compileSdk = flutter.compileSdkVersion
    ndkVersion = flutter.ndkVersion

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    defaultConfig {
        // TODO: Specify your own unique Application ID (https://developer.android.com/studio/build/application-id.html).
        applicationId = "com.pc1500.pc1500_ble"
        // You can update the following values to match your application needs.
        // For more information, see: https://flutter.dev/to/review-gradle-config.
        minSdk = flutter.minSdkVersion
        targetSdk = flutter.targetSdkVersion
        // Uses the version code from pubspec.yaml. When using split APKs, 1000 * ABI_VERSION
        // is added automatically by Flutter. (https://developer.android.com/studio/build/configure-apk-splits#configure-APK-versions)
        // You can force using the value of versionCode by specifying the `-P force-version-code-ignoring-abi=true`
        // flag during build.
        versionCode = flutter.versionCode
        versionName = flutter.versionName
    }

    signingConfigs {
        if (keyPropertiesFile.exists()) {
            create("release") {
                storeFile = file(keyProperties.getProperty("storeFile"))
                storePassword = keyProperties.getProperty("storePassword")
                keyAlias = keyProperties.getProperty("keyAlias")
                keyPassword = keyProperties.getProperty("keyPassword")
            }
        }
    }

    buildTypes {
        release {
            signingConfig = if (keyPropertiesFile.exists()) signingConfigs.getByName("release")
                            else signingConfigs.getByName("debug")
        }
    }
}

kotlin {
    compilerOptions {
        jvmTarget = org.jetbrains.kotlin.gradle.dsl.JvmTarget.JVM_17
    }
}

flutter {
    source = "../.."
}

// The APK is PC1500BLEHost-<mode>.apk, not app-<mode>.apk. Flutter still
// copies it to flutter-apk/app-<mode>.apk (the flutter tool looks for that
// name), so the named one is copied there too.
base {
    archivesName = "PC1500BLEHost"
}
val outputsDir = layout.buildDirectory.dir("outputs")
tasks.configureEach {
    val mode = Regex("assemble(Debug|Profile|Release)").matchEntire(name)?.groupValues?.get(1)?.lowercase()
        ?: return@configureEach
    doLast {
        val outputs = outputsDir.get().asFile
        val apk = File(outputs, "apk/$mode/PC1500BLEHost-$mode.apk")
        if (apk.exists()) apk.copyTo(File(outputs, "flutter-apk/PC1500BLEHost-$mode.apk"), overwrite = true)
    }
}
