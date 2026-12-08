package com.tucavr.download

import com.tucavr.R
import com.tucavr.TestPaths
import org.junit.Assert.assertEquals
import org.junit.Test
import org.w3c.dom.Element
import java.io.File
import java.util.Locale
import javax.xml.parsers.DocumentBuilderFactory

class DownloadNotificationTextTest {
    private val oneAndAHalfMibPerSecond = 1_572_864L

    @Test
    fun `english uses a decimal point in the speed`() {
        assertEquals(
            "Movie.mkv (45% • 1.5 MB/s)",
            DownloadService.progressText("Movie.mkv", 45, oneAndAHalfMibPerSecond, resources("values", Locale("en"))),
        )
    }

    @Test
    fun `portuguese and spanish use a decimal comma in the speed`() {
        assertEquals(
            "Filme.mkv (45% • 1,5 MB/s)",
            DownloadService.progressText("Filme.mkv", 45, oneAndAHalfMibPerSecond, resources("values-pt-rBR", Locale("pt", "BR"))),
        )
        assertEquals(
            "Película.mkv (45% • 1,5 MB/s)",
            DownloadService.progressText("Película.mkv", 45, oneAndAHalfMibPerSecond, resources("values-es", Locale("es"))),
        )
    }

    @Test
    fun `text without stats shows only the name and the percentage`() {
        for ((dir, locale) in LOCALES) {
            assertEquals("Movie.mkv (7%)", DownloadService.progressText("Movie.mkv", 7, null, resources(dir, locale)))
        }
    }

    /**
     * Stands in for Resources.getString(id, args), which formats with the first locale of the
     * resources' configuration — the locale localizedStrings() sets from the app language.
     */
    private fun resources(
        valuesDir: String,
        locale: Locale,
    ): (Int, Array<out Any>) -> String {
        val templates = parseStrings(File(TestPaths.moduleDir, "src/main/res/$valuesDir/strings.xml"))
        return { id, args ->
            val name = RESOURCE_NAMES[id] ?: error("Unexpected string resource id $id")
            val template = templates[name] ?: error("$name missing from $valuesDir/strings.xml")
            String.format(locale, template, *args)
        }
    }

    private fun parseStrings(file: File): Map<String, String> {
        val nodes = DocumentBuilderFactory.newInstance().newDocumentBuilder().parse(file).getElementsByTagName("string")
        return (0 until nodes.length).associate { i ->
            val element = nodes.item(i) as Element
            element.getAttribute("name") to element.textContent
        }
    }

    private companion object {
        val LOCALES = listOf("values" to Locale("en"), "values-pt-rBR" to Locale("pt", "BR"), "values-es" to Locale("es"))

        val RESOURCE_NAMES =
            mapOf(
                R.string.downloads_notification_progress_format to "downloads_notification_progress_format",
                R.string.downloads_notification_progress_speed_format to "downloads_notification_progress_speed_format",
                R.string.downloads_speed_mbps_format to "downloads_speed_mbps_format",
            )
    }
}
