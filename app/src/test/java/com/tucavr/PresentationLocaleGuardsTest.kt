package com.tucavr

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/**
 * Guards the in-app language switch (#296). Android builds a Presentation's context from a fresh
 * window context that drops the locale override of the context passed to its constructor, so
 * each panel has to localize the context it got from the framework and build every view from it.
 * Nothing here runs the framework: whether the strings change on screen needs the headset.
 */
class PresentationLocaleGuardsTest {
    @Test
    fun `view based presentations build every view from the localized context`() {
        VIEW_PRESENTATIONS.forEach { path ->
            val source = stripComments(read(path))
            assertTrue(
                "$path must derive uiContext from the context Presentation built (#296)",
                source.contains("createPresentationUiContext(super.getContext())"),
            )
            // Above the class body is the constructor, whose parameters may be called context.
            val body = source.substringAfter(") : Presentation(").substringAfter("{")
            val bareUses = BARE_CONTEXT.findAll(body).map { lineOf(body, it.range.first) }.toList()
            assertEquals(
                "$path must use uiContext, not the Presentation context, for views and strings (#296)",
                emptyList<String>(),
                bareUses,
            )
        }
    }

    @Test
    fun `player bar builders build every view from the localized context they receive`() {
        PLAYER_BAR_BUILDERS.forEach { path ->
            val source = stripComments(read(path))
            assertTrue("$path must take the localized context as uiContext (#371)", source.contains("uiContext: Context"))
            val bareUses =
                (BARE_CONTEXT.findAll(source) + BARE_GET_STRING.findAll(source)).map { lineOf(source, it.range.first) }.toList()
            assertEquals(
                "$path must build views and read strings only from uiContext (#371)",
                emptyList<String>(),
                bareUses,
            )
        }
    }

    @Test
    fun `compose presentation provides the localized context and can refresh it`() {
        val source = stripComments(read(BASE_COMPOSE_PRESENTATION))
        assertTrue(
            "BaseComposePresentation must derive its context from the one Presentation built (#296)",
            source.contains("createPresentationUiContext(super.getContext())"),
        )
        assertTrue(
            "BaseComposePresentation must provide the localized LocalContext to its content (#296)",
            source.contains("LocalContext provides"),
        )
        assertTrue(
            "BaseComposePresentation must provide the localized LocalResources so stringResource follows a live switch (#329)",
            source.contains("LocalResources provides"),
        )
        assertTrue(
            "BaseComposePresentation must expose refreshLocalization() for a live switch (#296)",
            source.contains("fun refreshLocalization()"),
        )

        val screen = stripComments(read(WEB_BROWSER_SCREEN))
        assertTrue(
            "WebBrowserScreen's WebView clients outlive a switch, so they must read the context through state (#296)",
            screen.contains("rememberUpdatedState(LocalContext.current)"),
        )

        val rebuild = functionBody(read(VR_ACTIVITY), "private fun rebuildPresentations(")
        assertTrue(
            "rebuildPresentations must refresh the browser presentation (#296)",
            rebuild.contains("browserPresentation?.refreshLocalization()"),
        )
    }

    @Test
    fun `activity follows a system locale change only when the UI language changes`() {
        val onConfigurationChanged = functionBody(stripComments(read(VR_ACTIVITY)), "override fun onConfigurationChanged(")
        val previousLocale = onConfigurationChanged.indexOf("val previousLocale = languageStore.resolveLocale(startupSystemLocale)")
        assertTrue(
            "previousLocale must be read before startupSystemLocale takes the new locale, or the comparison never sees a change (#328)",
            previousLocale in 0 until onConfigurationChanged.indexOf("startupSystemLocale = newConfig.locales[0]"),
        )
        val unchangedReturn = onConfigurationChanged.indexOf("resolveLocale(startupSystemLocale) == previousLocale) return")
        val subtitle = onConfigurationChanged.indexOf("nativeSetPreferredSubtitleLanguage(")
        val rebuild = onConfigurationChanged.indexOf("rebuildPresentations(")
        assertTrue(
            "onConfigurationChanged must update the subtitle language and rebuild the panels when AUTO follows a new system locale (#328)",
            subtitle >= 0 && rebuild >= 0,
        )
        assertTrue(
            "configChanges also routes density, orientation and uiMode here, so only a new UI language may rebuild the panels (#328)",
            unchangedReturn in 0 until minOf(subtitle, rebuild),
        )
        assertTrue(
            "the rebuild after a system locale change must keep the screen the user is on (#328)",
            onConfigurationChanged.contains("currentDestination"),
        )

        val rebuildBody = functionBody(stripComments(read(VR_ACTIVITY)), "private fun rebuildPresentations(")
        val hideModal = rebuildBody.indexOf("if (debugStatsMode != DebugStatsDisplayMode.COMPACT) modalPresentation?.dismissModal()")
        assertTrue(
            "the rebuild must hide the native modal panel before dropping the modal presentation, unless compact stats keep it (#328)",
            hideModal >= 0 && hideModal < rebuildBody.indexOf("modalPresentation?.dismiss()"),
        )
    }

    @Test
    fun `activity keeps the default locale and its strings in the app language`() {
        val source = stripComments(read(VR_ACTIVITY))
        assertTrue(
            "VRActivity must override onConfigurationChanged to refresh the system locale (#296)",
            source.contains("override fun onConfigurationChanged("),
        )
        assertTrue(
            "VRActivity must set the default Locale to the app language (#296)",
            source.contains("Locale.setDefault("),
        )
        val bareLookups = BARE_GET_STRING.findAll(source).map { lineOf(source, it.range.first) }.toList()
        assertEquals(
            "VRActivity string lookups must go through the localized context, whose resources follow a live switch (#296)",
            emptyList<String>(),
            bareLookups,
        )
    }

    @Test
    fun `classes extracted from the activity read strings from its localized context`() {
        ACTIVITY_CLASSES.forEach { path ->
            val source = stripComments(read(path))
            val bareLookups = ACTIVITY_RESOURCES.findAll(source).map { lineOf(source, it.range.first) }.toList()
            assertEquals(
                "$path must read strings from activity.localizedContext(), whose resources follow a live switch (#296, #369)",
                emptyList<String>(),
                bareLookups,
            )
        }
    }

    @Test
    fun `download service resolves every string in the current app language`() {
        val source = stripComments(read(DOWNLOAD_SERVICE))
        val localizedStrings = source.substringAfter("private fun localizedStrings(): Context {").substringBefore("\n    }\n")
        assertTrue(
            "DownloadService must re-read the app language for each notification and rename the channel on a change (#296)",
            localizedStrings.contains("createLocalizedContext(") &&
                localizedStrings.contains("createNotificationChannel("),
        )
        assertTrue(
            "DownloadService must key its strings on the resolved locale, which under AUTO follows a system locale change (#328)",
            localizedStrings.contains("store.resolveLocale(systemLocale)") && !localizedStrings.contains("stringsLanguage"),
        )
        assertTrue(
            "DownloadService must rebuild its strings whenever the resolved locale differs from the cached one (#328)",
            localizedStrings.contains("if (locale != stringsLocale)") && localizedStrings.contains("stringsLocale = locale"),
        )
        val bareLookups = BARE_GET_STRING.findAll(source).map { lineOf(source, it.range.first) }.toList()
        assertEquals(
            "DownloadService strings must come from localizedStrings(), which follows a switch made mid-download (#296)",
            emptyList<String>(),
            bareLookups,
        )
        assertFalse(
            "DownloadService must take the channel description from strings.xml (#296)",
            Regex("""description\s*=\s*"""").containsMatchIn(source),
        )
    }

    private fun read(path: String): String {
        val file = File(TestPaths.mainSources, path)
        assertTrue("File must exist: ${file.path}", file.exists())
        return file.readText()
    }

    private fun functionBody(
        source: String,
        signature: String,
    ): String =
        source
            .substringAfter(signature)
            .substringBefore("\n    override fun ")
            .substringBefore("\n    private fun ")
            .substringBefore("\n    fun ")

    private fun stripComments(source: String): String =
        source
            .replace(Regex("""/\*[\s\S]*?\*/"""), "")
            .replace(Regex("""(?m)//.*$"""), "")

    private fun lineOf(
        text: String,
        index: Int,
    ): String = text.substring(text.lastIndexOf('\n', index) + 1, text.indexOf('\n', index).takeIf { it >= 0 } ?: text.length).trim()

    private companion object {
        const val VR_ACTIVITY = "com/tucavr/VRActivity.kt"
        const val WEB_BROWSER_SCREEN = "com/tucavr/browser/ui/WebBrowserScreen.kt"
        const val BASE_COMPOSE_PRESENTATION = "com/tucavr/presentation/BaseComposePresentation.kt"
        const val DOWNLOAD_SERVICE = "com/tucavr/download/DownloadService.kt"

        val VIEW_PRESENTATIONS =
            listOf(
                "com/tucavr/VRPresentation.kt",
                "com/tucavr/VRControlsPresentation.kt",
                "com/tucavr/VRModalPresentation.kt",
            )

        val PLAYER_BAR_BUILDERS =
            listOf(
                "com/tucavr/controls/ControlsTopRow.kt",
                "com/tucavr/controls/ControlsTimelineRow.kt",
                "com/tucavr/controls/ControlsButtonsRow.kt",
                "com/tucavr/controls/ControlsLeftButtons.kt",
                "com/tucavr/controls/ControlsCenterButtons.kt",
                "com/tucavr/controls/ControlsRightButtons.kt",
            )

        val ACTIVITY_CLASSES =
            listOf(
                "com/tucavr/DebugCommandReceiver.kt",
                "com/tucavr/ModalCoordinator.kt",
                "com/tucavr/BrowserSessionCoordinator.kt",
                "com/tucavr/SecondScreenCoordinator.kt",
                "com/tucavr/PlaybackLauncher.kt",
            )

        // `context` read as Dialog.getContext(): not `x.context`, not a named argument or declaration.
        val BARE_CONTEXT = Regex("""(?<![.\w@])context\b(?!\s*[:=](?!=))""")

        // getString(...) called on the Activity itself; intent.getStringExtra and cursor.getString are not.
        val BARE_GET_STRING = Regex("""(?<![.\w])getString\(""")

        // The activity's own resources keep the language it was launched in.
        val ACTIVITY_RESOURCES = Regex("""\bactivity\.(getString|getText|resources)\b""")
    }
}
