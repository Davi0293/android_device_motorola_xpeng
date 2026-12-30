import java.util.Properties
import org.jetbrains.kotlin.gradle.dsl.JvmTarget

// XpengCamera without org.xpeng.parts (RedMagic OS port): the same sources as the AOSPA app, plus the two services the
// camera uses from there, which run inside this app under names of its own. The NPU libraries come from
// apps/parts/nn-bundle (stage-npu.py); the models stay on the ROM side, /system_ext/etc/xpeng/nn.
// Environment: XPENG_CAMERA_OUT = build folder, XPENG_CAMERA_KEY = properties file with storeFile, storePassword, keyAlias,
// XPENG_CAMERA_ICON = res folder with another launcher icon, XPENG_CAMERA_PARTS=1: for a ROM that has org.xpeng.parts
// (AOSPA), so without its services inside.
plugins {
    alias(libs.plugins.android.application)
    alias(libs.plugins.kotlin.compose)
}

val camera = file("../../app/src/main")
val parts = file("../../../parts")
val inRom = System.getenv("XPENG_CAMERA_PARTS") == "1"
System.getenv("XPENG_CAMERA_OUT")?.let { layout.buildDirectory = file(it) }

/** Copies the sources and gives the two providers this app's names (they are strings; the class names stay). */
abstract class StandaloneSources : DefaultTask() {
    @get:InputFiles @get:PathSensitive(PathSensitivity.RELATIVE) abstract val sources: ConfigurableFileCollection
    @get:Input abstract val partsInRom: Property<Boolean>
    @get:OutputDirectory abstract val output: DirectoryProperty

    @TaskAction fun run() {
        val out = output.get().asFile
        out.deleteRecursively()
        var renamed = 0
        sources.asFileTree.visit {
            if (isDirectory) return@visit
            val old = file.readText()
            val new = if (partsInRom.get()) old else old.replace("\"org.xpeng.parts.nn\"", "\"org.xpeng.camera.nn\"")
                .replace("\"org.xpeng.parts.torch\"", "\"org.xpeng.camera.torch\"")
                .replace("\"content://org.xpeng.parts.torch\"", "\"content://org.xpeng.camera.torch\"")
            if (new != old) renamed++
            val to = out.resolve(path)
            check(!to.exists()) { "two sources named $path" }
            to.parentFile.mkdirs()
            // the name in Material 3 1.5 (Gradle); AOSPA's tree has an earlier one
            to.writeText(new.replace("ToggleButtonDefaults.toggleButtonColors(", "ToggleButtonDefaults.colors("))
        }
        val expected = if (partsInRom.get()) 0 else 4
        check(renamed == expected) { "expected the provider names in $expected files, found them in $renamed" }
    }
}

val standaloneSources = tasks.register<StandaloneSources>("standaloneSources") {
    sources.from(fileTree(camera.resolve("java")))
    partsInRom.set(inRom)
    if (!inRom) sources.from(fileTree(parts.resolve("app/src/main/java")) {
        include("org/xpeng/parts/nn/*.kt", "org/xpeng/parts/TorchProvider.kt", "org/xpeng/parts/TorchStrength.kt",
                "org/xpeng/parts/SysProp.kt")
    })
}

/** The NPU runtime, in the folder layout the packager wants */
abstract class NpuLibraries : DefaultTask() {
    @get:InputFiles @get:PathSensitive(PathSensitivity.NAME_ONLY) abstract val libraries: ConfigurableFileCollection
    @get:OutputDirectory abstract val output: DirectoryProperty

    @TaskAction fun run() {
        val out = output.get().asFile.resolve("arm64-v8a")
        out.deleteRecursively()
        check(libraries.files.size == 4) { "run apps/parts/stage-npu.py first" }
        libraries.forEach { it.copyTo(out.resolve(it.name)) }
    }
}

// (libonnxruntime.so is packed with libxpnn, which links it)
val npuLibraries = tasks.register<NpuLibraries>("npuLibraries") {
    libraries.from(fileTree(parts.resolve("nn-bundle/lib")) { include("*.so"); exclude("libonnxruntime.so") })
}

android {
    namespace = "org.xpeng.camera"
    // Compose 1.13 needs API 37.1+ (platforms;android-37.2)
    compileSdk {
        version = release(37) { minorApiLevel = 2 }
    }

    defaultConfig {
        applicationId = "org.xpeng.camera"
        minSdk = 36
        targetSdk = 37
        versionCode = 2
        versionName = "0.2.0"
        ndk { abiFilters += "arm64-v8a" }
        externalNativeBuild {
            cmake {
                // NDK r28 supports up to API 35; nothing newer is needed by the native code
                arguments += listOf("-DANDROID_STL=c++_static", "-DANDROID_PLATFORM=android-35")
                targets += if (inRom) listOf("xpcam") else listOf("xpcam", "xpnn")
            }
        }
    }

    sourceSets["main"].apply {
        manifest.srcFile(camera.resolve("AndroidManifest.xml"))
        res.setSrcDirs(listOf(camera.resolve("res")))
        java.setSrcDirs(emptyList<File>())
    }
    // another launcher icon (a res folder), over the app's own
    System.getenv("XPENG_CAMERA_ICON")?.let { sourceSets["release"].res.srcDir(it) }

    val key = System.getenv("XPENG_CAMERA_KEY")?.let { f -> Properties().apply { file(f).inputStream().use { load(it) } } }
    if (key != null) {
        signingConfigs.create("release") {
            storeFile = file(key.getProperty("storeFile"))
            storePassword = key.getProperty("storePassword")
            keyAlias = key.getProperty("keyAlias")
            keyPassword = key.getProperty("storePassword")
        }
    }
    buildTypes {
        release {
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard-rules.pro")
            signingConfig = signingConfigs.findByName("release")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_21
        targetCompatibility = JavaVersion.VERSION_21
    }

    buildFeatures {
        compose = true
        buildConfig = true
    }

    externalNativeBuild {
        cmake {
            path = file("cpp/CMakeLists.txt")
            version = "3.31.6"
            buildStagingDirectory = layout.buildDirectory.dir("cxx").get().asFile
        }
    }

    packaging.jniLibs {
        useLegacyPackaging = true               // NnProvider loads the libraries by path
        keepDebugSymbols += listOf("**/libQnn*.so", "**/libonnxruntime.so", "**/libcdsprpc.so")
    }
    lint.checkReleaseBuilds = false
}

androidComponents.onVariants { variant ->
    variant.sources.kotlin!!.addGeneratedSourceDirectory(standaloneSources, StandaloneSources::output)
    if (!inRom) {
        variant.sources.jniLibs!!.addGeneratedSourceDirectory(npuLibraries, NpuLibraries::output)
        variant.sources.manifests.addStaticManifestFile("src-manifest.xml")
    }
}

kotlin {
    compilerOptions {
        jvmTarget.set(JvmTarget.JVM_21)
        optIn.addAll(
            "androidx.compose.material3.ExperimentalMaterial3Api",
            "androidx.compose.material3.ExperimentalMaterial3ExpressiveApi",
        )
    }
}

dependencies {
    implementation(libs.androidx.core.ktx)
    implementation(libs.androidx.activity.compose)
    implementation(libs.androidx.lifecycle.runtime.compose)
    implementation(libs.androidx.lifecycle.viewmodel.compose)
    implementation(libs.androidx.exifinterface)
    implementation(libs.androidx.datastore.preferences)
    implementation(libs.androidx.graphics.shapes)
    implementation(libs.kotlinx.coroutines.android)
    implementation(libs.zxing.core)

    implementation(platform(libs.compose.bom))
    implementation(libs.compose.ui)
    implementation(libs.compose.ui.graphics)
    implementation(libs.compose.foundation)
    implementation(libs.compose.material3)
    implementation(libs.compose.material.icons.extended)
    implementation(libs.compose.ui.tooling.preview)
}
