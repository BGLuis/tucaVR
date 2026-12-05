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
            "BaseComposePresentation must expose refreshLocalization() for a live switch (#296)",
            source.contains("fun refreshLocalization()"),
        )

        val screen = stripComments(read(WEB_BROWSER_SCREEN))
        assertTrue(
            "WebBrowserScreen's Gecko delegates outlive a switch, so they must read the context through state (#296)",
            screen.contains("rememberUpdatedState(LocalContext.current)"),
        )

        val activity = read(VR_ACTIVITY)
        val rebuild =
            activity
                .substringAfter("private fun rebuildPresentationsOnSettings(")
                .substringBefore("\n    override fun ")
                .substringBefore("\n    private fun ")
                .substringBefore("\n    fun ")
        assertTrue(
            "rebuildPresentationsOnSettings must refresh the browser presentation (#296)",
            rebuild.contains("browserPresentation?.refreshLocalization()"),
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
    fun `download service resolves every string in the current app language`() {
        val source = stripComments(read(DOWNLOAD_SERVICE))
        val localizedStrings = source.substringAfter("private fun localizedStrings(): Context {").substringBefore("\n    }\n")
        assertTrue(
            "DownloadService must re-read the app language for each notification and rename the channel on a change (#296)",
            localizedStrings.contains("store.get()") &&
                localizedStrings.contains("createLocalizedContext(") &&
                localizedStrings.contains("createNotificationChannel("),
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

        // `context` read as Dialog.getContext(): not `x.context`, not a named argument or declaration.
        val BARE_CONTEXT = Regex("""(?<![.\w@])context\b(?!\s*[:=](?!=))""")

        // getString(...) called on the Activity itself; intent.getStringExtra and cursor.getString are not.
        val BARE_GET_STRING = Regex("""(?<![.\w])getString\(""")
    }
}
