plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.retroai.scaler"
    compileSdk = 34
    ndkVersion = "25.2.9519653"

    defaultConfig {
        applicationId = "com.retroai.scaler"
        minSdk = 30 // Android 11+
        targetSdk = 34
        // Launchers cache the icon by package and version, so reinstalling at
        // the same version leaves the old one on the home screen no matter what
        // is in the APK. Bump this when the icon changes.
        // versionCode is an opaque counter that may only ever go up, and it is
        // already at 2 from an icon change. It deliberately does NOT track
        // versionName - resetting it to 1 for the 1.0 release would be a
        // downgrade to anything already installed.
        versionCode = 7
        versionName = "1.2.3"

        testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
        
        ndk {
            abiFilters.addAll(setOf("arm64-v8a"))
        }

        externalNativeBuild {
            cmake {
                cppFlags.addAll(listOf("-std=c++17", "-O3", "-fexceptions", "-frtti", "-fopenmp", "-flto"))
                arguments.addAll(listOf(
                    "-DANDROID_STL=c++_shared",
                    "-DANDROID_ARM_NEON=TRUE"
                ))
            }
        }
    }

    // A FIXED debug keystore, committed on purpose.
    //
    // Gradle otherwise auto-generates ~/.android/debug.keystore, which on a CI
    // runner is fresh every run: each build would carry a different signature
    // and installing a new APK over an older one fails with
    // INSTALL_FAILED_UPDATE_INCOMPATIBLE. Pinning it keeps local and CI builds
    // interchangeable.
    //
    // This is a DEBUG key. It is not secret and must never be used to sign a
    // release - that needs a private keystore injected from CI secrets.
    signingConfigs {
        getByName("debug") {
            storeFile = rootProject.file("debug.keystore")
            storePassword = "android"
            keyAlias = "Sanker"
            keyPassword = "android"
        }

        // Release signing comes from the environment and NOWHERE else.
        //
        // There is deliberately no fallback. A missing variable leaves this
        // config empty and the build graph check below fails the build, because
        // the alternative - quietly signing a release with the committed debug
        // key - produces an APK that looks fine, installs fine, and is signed
        // with a private key that is public in this repository.
        create("release") {
            val keystore = System.getenv("SIGNING_KEYSTORE_FILE")
            if (!keystore.isNullOrBlank()) {
                storeFile = file(keystore)
                storePassword = System.getenv("SIGNING_STORE_PASSWORD")
                keyAlias = System.getenv("SIGNING_KEY_ALIAS")
                keyPassword = System.getenv("SIGNING_KEY_PASSWORD")
            }
        }
    }

    buildTypes {
        release {
            // R8 stays OFF for now. Turning it on has to be preceded by
            // verifying that the JNI entry points
            // (Java_com_retroai_scaler_jni_NativeBridge_*) and ncnn's
            // reflective paths survive shrinking - that is a device round trip
            // of its own and does not belong in the same change as the first
            // signed build.
            isMinifyEnabled = false
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
            signingConfig = signingConfigs.getByName("release")
        }
        debug {
            isMinifyEnabled = false
            isDebuggable = true
            signingConfig = signingConfigs.getByName("debug")
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    buildFeatures {
        viewBinding = true
    }

    // The shim binary ships INSIDE the APK, as an asset.
    //
    // §12 of the design book says the shim must not end up in the APK, and that
    // was about the wrong thing: it must not be built by the app's CMake and
    // land in lib/ as if it were one of our native libraries. It very much has
    // to be distributed, because installing it into RetroArch is a file the
    // player has to pick, and they have to get that file from somewhere.
    //
    // Generated rather than committed, so there is one source of truth and no
    // way for a stale copy to ship. shim/build.sh refuses to produce a binary
    // RetroArch would reject, so that gate applies to the packaged copy too.
    // The asset source directory is wired to the task that produces it, below,
    // rather than named here as a bare path - see buildShim.
}

val buildShim = tasks.register<Exec>("buildShim") {
    group = "build"
    description = "Builds the libretro shim and stages it as an APK asset."

    // Declared inputs and outputs, so Gradle knows this task PRODUCES the
    // directory the asset merge consumes.
    //
    // Without the outputs declaration the dependency still orders the tasks,
    // but the merge reads a stale snapshot of a directory nothing claims to
    // write - so the APK ships the PREVIOUS shim, and only the NEXT build
    // picks up a change. Measured: after editing shim.c, the staged file was
    // 109128 bytes while the APK built in the same invocation carried 102640,
    // and a second build with no source change corrected it.
    //
    // That is the worst shape a build bug can take. Nothing fails, the APK is
    // signed and installs, and the binary inside is one revision behind - so
    // the shim is tested against a change it does not contain.
    inputs.files(fileTree("${rootProject.projectDir}/shim") {
        exclude("**/build/**")
    }).withPropertyName("shimSources").withPathSensitivity(PathSensitivity.RELATIVE)
    outputs.dir(layout.buildDirectory.dir("generated/shimAssets"))
        .withPropertyName("shimAssets")

    commandLine("bash", "${rootProject.projectDir}/shim/build.sh")
    doLast {
        val out = layout.buildDirectory.dir("generated/shimAssets/shim").get().asFile
        out.mkdirs()
        val built = File(rootProject.projectDir, "build-shim/vbam_shim_libretro_android.so")
        if (!built.isFile) {
            throw GradleException("shim/build.sh reported success but produced no binary at $built")
        }
        built.copyTo(File(out, built.name), overwrite = true)
    }
}

// Registering the TASK as the asset source, rather than the path it happens to
// write to, is what carries the dependency to every consumer automatically -
// the asset merge, but also lint's analysis and anything AGP adds later. The
// previous form named the directory and hand-wired only the merge, which left
// every other consumer reading a directory nothing claimed to produce; Gradle
// reports exactly that once the task declares its outputs.
android.sourceSets["main"].assets.srcDir(buildShim)

/*
 * And an explicit hook onto preBuild, because srcDir(taskProvider) DID NOT
 * carry the dependency.
 *
 * That is not a theory. With the source set wired to the task and the old
 * dependsOn removed, a real content change to shim.c produced:
 *
 *     > Task :app:mergeDebugAssets UP-TO-DATE
 *     BUILD SUCCESSFUL
 *
 * buildShim never entered the graph at all, so nothing rebuilt and the APK
 * kept the previous binary. Declaring the task as an asset source is enough
 * for Gradle to WARN that a consumer reads an undeclared output, but not
 * enough to make anything actually run it.
 *
 * preBuild is the one node every Android task path goes through, so hanging it
 * there cannot be routed around by whichever consumer AGP adds next - which is
 * exactly how the merge*Assets hook failed. It stays cheap because the task
 * declares its inputs and outputs: unchanged shim sources skip it.
 */
tasks.named("preBuild") { dependsOn(buildShim) }

dependencies {
    implementation("androidx.core:core-ktx:1.12.0")
    implementation("androidx.appcompat:appcompat:1.6.1")
    implementation("com.google.android.material:material:1.11.0")
    implementation("androidx.constraintlayout:constraintlayout:2.1.4")
    implementation("androidx.lifecycle:lifecycle-runtime-ktx:2.7.0")
    implementation("androidx.lifecycle:lifecycle-service:2.7.0")
    implementation("org.jetbrains.kotlinx:kotlinx-coroutines-android:1.7.3")

    testImplementation("junit:junit:4.13.2")
    androidTestImplementation("androidx.test.ext:junit:1.1.5")
    androidTestImplementation("androidx.test.espresso:espresso-core:3.5.1")
}

// A shader that fails to compile does not crash - the renderer degrades to a
// fully transparent overlay, which is the safety design working as intended.
// The cost is that a broken shader presents as "the enhanced picture vanished"
// with one line in logcat as the only evidence. Catch it here instead.
val checkShaders = tasks.register<Exec>("checkShaders") {
    group = "verification"
    description = "Compiles the GLSL embedded in the C++ sources."
    commandLine("python3", "${rootProject.projectDir}/tools/check_shaders.py")
}

// The offline HD-2D pipeline in the model repository has to be the same thing
// the shader ships, or every offline evaluation is measuring a pipeline nobody
// runs. Both halves of that have already failed once: 13.5 records a wide
// average validated against numpy that was a different operation on the device
// and did nothing, 13.11 records the mip read that hid the shimmer for months,
// and the shading constants had silently drifted to a 10% brightness
// difference. All three were "kept in step by hand". Skips itself when the
// model repository is not checked out alongside.
val checkShadingParity = tasks.register<Exec>("checkShadingParity") {
    group = "verification"
    description = "Checks the offline HD-2D pipeline against the shipped shader."
    commandLine("python3", "${rootProject.projectDir}/tools/check_shading_parity.py")
}

// The vector the scroll estimator returns shifts the depth the lighting is
// built from, so a wrong one does not fail loudly - it drags the shading away
// from the picture, which looks like the artefact it exists to remove. 13.3
// records the previous motion-compensation attempt here going in with the sign
// reversed and being measured twice before anyone noticed.
val checkScrollEstimator = tasks.register<Exec>("checkScrollEstimator") {
    group = "verification"
    description = "Checks the scroll estimator recovers known scrolls, sign included."
    commandLine("python3", "${rootProject.projectDir}/tools/check_scroll_estimator.py")
}

// The reflective LCD panel breaks the rule its neighbours in the same shader
// obey - it is deliberately not energy conserving - so "does it look about
// right" cannot tell a modelled dimming from an accidental one. Both faults it
// checks for were present in the first working version and neither was visible:
// a 4.5% channel cast from multiplying two correlated functions of x, and a
// lag accumulator that froze several levels short of its target at the slow
// end of the slider. Section 3 records the identical class of fault in the CRT
// masks going unnoticed for months.
val checkLcdPanel = tasks.register<Exec>("checkLcdPanel") {
    group = "verification"
    description = "Checks the LCD panel's grid energy, palette and lag."
    commandLine("python3", "${rootProject.projectDir}/tools/check_lcd_panel.py")
}

tasks.matching { it.name.startsWith("compile") && it.name.endsWith("Kotlin") }
    .configureEach {
        dependsOn(checkShaders, checkShadingParity, checkScrollEstimator, checkLcdPanel)
    }

// Lint runs on DEBUG assembly, not just on release.
//
// It exists here for one class of bug: an API newer than minSdk. Those compile
// without a murmur against compileSdk 34 and throw NoSuchMethodError on the
// device, which is a handheld an hour of round trips away. One shipped that
// way - Arrays.equals(byte[], int, int, byte[], int, int) is Java 9, so API 33,
// against minSdk 30 - and it took the frame link down once per frame while
// reading, on a machine that could have been told in thirty seconds.
//
// Debug rather than release because debug is what gets installed and tested.
// Gradle caches the result, so an unchanged build skips it; only changed
// sources pay.
tasks.matching { it.name == "assembleDebug" }
    .configureEach { dependsOn("lintDebug") }

// Refuse to assemble a release without real signing credentials.
//
// Checked on the task graph rather than in a doFirst: assembleRelease is a
// lifecycle task, so its own doFirst runs AFTER packaging has already produced
// the APK - far too late to stop anything. whenReady fires before the first
// task executes, and only when a release assembly is actually being asked for,
// so debug builds are unaffected.
//
// Losing this key means never being able to update an installed user again -
// the signature will not match, so their only route is uninstall and lose
// their saves. That is the asymmetry that makes "fail loudly" the only
// acceptable behaviour here.
gradle.taskGraph.whenReady {
    val assemblingRelease = allTasks.any {
        (it.name.startsWith("assemble") || it.name.startsWith("bundle")) &&
            it.name.endsWith("Release")
    }
    if (!assemblingRelease) return@whenReady

    val required = listOf(
        "SIGNING_KEYSTORE_FILE",
        "SIGNING_STORE_PASSWORD",
        "SIGNING_KEY_ALIAS",
        "SIGNING_KEY_PASSWORD"
    )
    val missing = required.filter { System.getenv(it).isNullOrBlank() }
    if (missing.isNotEmpty()) {
        throw GradleException(
            "Release signing is not configured - refusing to build an unsigned " +
                "or debug-signed release. Missing: ${missing.joinToString(", ")}. " +
                "In CI these come from the repository secrets; locally, export " +
                "them (SIGNING_KEYSTORE_FILE is a path to the .jks). " +
                "Use assembleDebug if you only wanted a build."
        )
    }
    val keystore = file(System.getenv("SIGNING_KEYSTORE_FILE"))
    if (!keystore.isFile) {
        throw GradleException("SIGNING_KEYSTORE_FILE does not exist: $keystore")
    }
}
