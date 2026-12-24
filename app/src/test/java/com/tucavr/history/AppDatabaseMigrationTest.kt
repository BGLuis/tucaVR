package com.tucavr.history

import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.sql.Connection
import java.sql.DriverManager

/**
 * Testes de migração do Room para `AppDatabase` (Fase 0.4, item R-05).
 *
 * O projeto evita Robolectric de propósito (ver comentário em `app/build.gradle.kts` sobre os
 * testes de `filebrowser`), e não há source set `androidTest`/emulador disponível para rodar
 * `androidx.room:room-testing` de verdade. Em vez disso, este teste executa o SQL bruto real das
 * migrations (`AppDatabase.MIGRATION_1_2_SQL`/`MIGRATION_2_3_SQL`/`MIGRATION_3_4_SQL` — as mesmas
 * listas que os objetos `Migration` de produção iteram) contra um banco SQLite real via
 * `org.xerial:sqlite-jdbc` (driver puro-JVM, sem dependência Android), partindo de um schema v1
 * (`playback_history`) construído manualmente a partir de [PlaybackHistory] — Room não exporta
 * schema JSON aqui (`exportSchema = false`), então não há arquivo de schema v1 para reidratar.
 *
 * Cobre o critério de DoD "migração v3 → v4 preserva todos os dados" (e, por extensão, a cadeia
 * inteira 1→4): insere uma linha em `playback_history` antes de qualquer migração e confirma que
 * ela sobrevive intacta depois das três.
 */
class AppDatabaseMigrationTest {
    private lateinit var connection: Connection

    // Espelha a tabela `playback_history` real (schema v1) — ver PlaybackHistory.kt.
    private val v1Schema =
        """
        CREATE TABLE IF NOT EXISTS `playback_history` (
            `historyKey` TEXT NOT NULL PRIMARY KEY,
            `title` TEXT NOT NULL,
            `mediaPath` TEXT NOT NULL,
            `positionMs` INTEGER NOT NULL,
            `durationMs` INTEGER NOT NULL,
            `lastPlayedAt` INTEGER NOT NULL,
            `thumbnailPath` TEXT,
            `sourceType` TEXT NOT NULL,
            `serverInfo` TEXT
        )
        """.trimIndent()

    @Before
    fun openInMemoryDatabase() {
        connection = DriverManager.getConnection("jdbc:sqlite::memory:")
        connection.createStatement().use { it.execute(v1Schema) }
    }

    @After
    fun closeDatabase() {
        connection.close()
    }

    private fun Connection.tableExists(name: String): Boolean {
        createStatement().use { stmt ->
            stmt.executeQuery("SELECT name FROM sqlite_master WHERE type='table' AND name='$name'").use { rs ->
                return rs.next()
            }
        }
    }

    private fun Connection.indexExists(name: String): Boolean {
        createStatement().use { stmt ->
            stmt.executeQuery("SELECT name FROM sqlite_master WHERE type='index' AND name='$name'").use { rs ->
                return rs.next()
            }
        }
    }

    private fun Connection.columnNames(table: String): List<String> {
        val cols = mutableListOf<String>()
        createStatement().use { stmt ->
            stmt.executeQuery("PRAGMA table_info(`$table`)").use { rs ->
                while (rs.next()) {
                    cols.add(rs.getString("name"))
                }
            }
        }
        return cols
    }

    private fun insertSampleHistoryRow() {
        connection.prepareStatement(
            "INSERT INTO `playback_history` " +
                "(historyKey, title, mediaPath, positionMs, durationMs, lastPlayedAt, thumbnailPath, sourceType, serverInfo) " +
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
        ).use { stmt ->
            stmt.setString(1, "local::/sdcard/Movies/clip.mp4")
            stmt.setString(2, "Clip de teste")
            stmt.setString(3, "/sdcard/Movies/clip.mp4")
            stmt.setLong(4, 12_345L)
            stmt.setLong(5, 600_000L)
            stmt.setLong(6, 1_700_000_000_000L)
            stmt.setString(7, null)
            stmt.setString(8, "LOCAL")
            stmt.setString(9, null)
            stmt.executeUpdate()
        }
    }

    private fun applyMigration(statements: List<String>) {
        connection.createStatement().use { stmt ->
            statements.forEach { stmt.execute(it) }
        }
    }

    @Test
    fun `migration 1 to 2 creates saved_servers with the expected columns`() {
        insertSampleHistoryRow()

        applyMigration(AppDatabase.MIGRATION_1_2_SQL)

        assertTrue("saved_servers deveria existir após MIGRATION_1_2", connection.tableExists("saved_servers"))
        assertEquals(
            listOf(
                "id", "name", "protocol", "host", "port", "path", "username", "domain",
                "isAutoDiscovered", "lastConnectedAt", "iconUrl", "extraJson",
            ),
            connection.columnNames("saved_servers"),
        )
    }

    @Test
    fun `migration 2 to 3 creates playlists and playlist_items with FK and index`() {
        applyMigration(AppDatabase.MIGRATION_1_2_SQL)
        applyMigration(AppDatabase.MIGRATION_2_3_SQL)

        assertTrue(connection.tableExists("playlists"))
        assertTrue(connection.tableExists("playlist_items"))
        assertTrue(
            "index_playlist_items_playlistId deveria existir após MIGRATION_2_3",
            connection.indexExists("index_playlist_items_playlistId"),
        )
        assertEquals(
            listOf("id", "name", "createdAt", "itemCount"),
            connection.columnNames("playlists"),
        )
        assertEquals(
            listOf("id", "playlistId", "mediaUri", "title", "durationMs", "position", "sourceType"),
            connection.columnNames("playlist_items"),
        )
    }

    @Test
    fun `migration 3 to 4 creates downloads with the expected columns and index`() {
        applyMigration(AppDatabase.MIGRATION_1_2_SQL)
        applyMigration(AppDatabase.MIGRATION_2_3_SQL)
        applyMigration(AppDatabase.MIGRATION_3_4_SQL)

        assertTrue("downloads deveria existir após MIGRATION_3_4", connection.tableExists("downloads"))
        assertTrue(
            "index_downloads_state deveria existir após MIGRATION_3_4",
            connection.indexExists("index_downloads_state"),
        )
        assertEquals(
            listOf(
                "id", "sourceUri", "sourceType", "destinationPath", "displayName", "totalBytes",
                "downloadedBytes", "state", "createdAt", "completedAt", "errorMessage", "serverId",
            ),
            connection.columnNames("downloads"),
        )
    }

    @Test
    fun `migration 4 to 5 creates folder_media_status and media_metadata_cache with the expected columns`() {
        applyMigration(AppDatabase.MIGRATION_1_2_SQL)
        applyMigration(AppDatabase.MIGRATION_2_3_SQL)
        applyMigration(AppDatabase.MIGRATION_3_4_SQL)
        applyMigration(AppDatabase.MIGRATION_4_5_SQL)

        assertTrue("folder_media_status deveria existir após MIGRATION_4_5", connection.tableExists("folder_media_status"))
        assertTrue("media_metadata_cache deveria existir após MIGRATION_4_5", connection.tableExists("media_metadata_cache"))
        assertEquals(
            listOf("folderKey", "hasPlayableMedia", "scanCompletedFully", "lastCheckedAt", "sourceKind"),
            connection.columnNames("folder_media_status"),
        )
        assertEquals(
            listOf(
                "mediaKey", "container", "containerLong", "durationMs", "bitRate", "format3dIndex",
                "detectionConfidence", "videoWidth", "videoHeight", "videoCodec", "fetchedAt",
            ),
            connection.columnNames("media_metadata_cache"),
        )
    }

    @Test
    fun `migration 6 to 7 creates custom_environment with the expected columns`() {
        applyMigration(AppDatabase.MIGRATION_6_7_SQL)

        assertTrue(connection.tableExists("custom_environment"))
        assertEquals(
            listOf("id", "name", "created_at_ms"),
            connection.columnNames("custom_environment"),
        )
    }

    @Test
    fun `full migration chain 1 to 8 preserves playback_history data untouched`() {
        insertSampleHistoryRow()

        applyMigration(AppDatabase.MIGRATION_1_2_SQL)
        applyMigration(AppDatabase.MIGRATION_2_3_SQL)
        applyMigration(AppDatabase.MIGRATION_3_4_SQL)
        applyMigration(AppDatabase.MIGRATION_4_5_SQL)
        applyMigration(AppDatabase.MIGRATION_5_6_SQL)
        applyMigration(AppDatabase.MIGRATION_6_7_SQL)
        applyMigration(AppDatabase.MIGRATION_7_8_SQL)

        connection.createStatement().use { stmt ->
            stmt.executeQuery("SELECT title, mediaPath, positionMs, durationMs, sourceType FROM playback_history").use { rs ->
                assertTrue("a linha inserida antes da migração deveria sobreviver", rs.next())
                assertEquals("Clip de teste", rs.getString("title"))
                assertEquals("/sdcard/Movies/clip.mp4", rs.getString("mediaPath"))
                assertEquals(12_345L, rs.getLong("positionMs"))
                assertEquals(600_000L, rs.getLong("durationMs"))
                assertEquals("LOCAL", rs.getString("sourceType"))
                assertFalse("deveria haver só uma linha", rs.next())
            }
        }

        // All nine tables from every version coexist after the complete migration chain.
        assertTrue(connection.tableExists("playback_history"))
        assertTrue(connection.tableExists("saved_servers"))
        assertTrue(connection.tableExists("playlists"))
        assertTrue(connection.tableExists("playlist_items"))
        assertTrue(connection.tableExists("downloads"))
        assertTrue(connection.tableExists("folder_media_status"))
        assertTrue(connection.tableExists("media_metadata_cache"))
        assertTrue(connection.tableExists("browser_bookmarks"))
        assertTrue(connection.tableExists("custom_environment"))

        val cols = connection.columnNames("media_metadata_cache")
        assertTrue(cols.contains("tracksJson"))
        assertTrue(cols.contains("tagsJson"))
        assertTrue(cols.contains("fileSizeBytes"))
    }

    @Test
    fun `migration 7 to 8 adds tracksJson tagsJson fileSizeBytes to media_metadata_cache`() {
        applyMigration(AppDatabase.MIGRATION_1_2_SQL)
        applyMigration(AppDatabase.MIGRATION_2_3_SQL)
        applyMigration(AppDatabase.MIGRATION_3_4_SQL)
        applyMigration(AppDatabase.MIGRATION_4_5_SQL)
        applyMigration(AppDatabase.MIGRATION_5_6_SQL)
        applyMigration(AppDatabase.MIGRATION_6_7_SQL)

        connection.prepareStatement(
            "INSERT INTO `media_metadata_cache` " +
                "(mediaKey, container, containerLong, durationMs, bitRate, " +
                "format3dIndex, detectionConfidence, videoWidth, videoHeight, videoCodec, fetchedAt) " +
                "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
        ).use { stmt ->
            stmt.setString(1, "test_key")
            stmt.setString(2, "mp4")
            stmt.setString(3, "QuickTime / MOV")
            stmt.setLong(4, 120_000L)
            stmt.setLong(5, 5_000_000L)
            stmt.setInt(6, 0)
            stmt.setInt(7, 4)
            stmt.setInt(8, 1920)
            stmt.setInt(9, 1080)
            stmt.setString(10, "h264")
            stmt.setLong(11, 1_700_000_000_000L)
            stmt.executeUpdate()
        }

        applyMigration(AppDatabase.MIGRATION_7_8_SQL)

        val cols = connection.columnNames("media_metadata_cache")
        assertTrue(cols.contains("tracksJson"))
        assertTrue(cols.contains("tagsJson"))
        assertTrue(cols.contains("fileSizeBytes"))

        connection.createStatement().use { stmt ->
            stmt.executeQuery(
                "SELECT tracksJson, tagsJson, fileSizeBytes " +
                    "FROM media_metadata_cache WHERE mediaKey = 'test_key'",
            ).use { rs ->
                assertTrue(rs.next())
                assertEquals("", rs.getString("tracksJson"))
                assertEquals("", rs.getString("tagsJson"))
                assertEquals(0L, rs.getLong("fileSizeBytes"))
            }
        }
    }

    @Test
    fun `migration 8 to 9 removes server credentials from downloads`() {
        applyMigration(AppDatabase.MIGRATION_3_4_SQL)
        connection.prepareStatement(
            "INSERT INTO `downloads` (id, sourceUri, sourceType, state, " +
                "destinationPath, displayName, totalBytes, downloadedBytes, createdAt) " +
                "VALUES (?, ?, ?, ?, '/tmp/v', 'v', 10, 5, 1)",
        ).use { stmt ->
            for ((id, uri, type, state) in listOf(
                listOf("done", "smb://nas:445\u0000share\u0000v\u0000user\u0000secret\u0000", "SMB", "COMPLETED"),
                listOf("paused", "sftp://nas:22\u0000v\u0000user\u0000secret\u0000pem", "SFTP", "PAUSED"),
                listOf("http", "http://nas/1.mp4", "HTTP", "PAUSED"),
            )) {
                stmt.setString(1, id)
                stmt.setString(2, uri)
                stmt.setString(3, type)
                stmt.setString(4, state)
                stmt.executeUpdate()
            }
        }

        applyMigration(AppDatabase.MIGRATION_8_9_SQL)

        val rows = mutableMapOf<String, Pair<String, String>>()
        connection.createStatement().use { stmt ->
            stmt.executeQuery("SELECT id, sourceUri, state FROM downloads").use { rs ->
                while (rs.next()) rows[rs.getString(1)] = rs.getString(2) to rs.getString(3)
            }
        }
        assertEquals(
            mapOf(
                "done" to ("" to "COMPLETED"),
                "paused" to ("" to "FAILED"),
                "http" to ("http://nas/1.mp4" to "PAUSED"),
            ),
            rows,
        )
    }

    @Test
    fun `migrations are idempotent via CREATE TABLE IF NOT EXISTS`() {
        // Todas as migrations usam CREATE TABLE/INDEX IF NOT EXISTS — reaplicar não deve falhar.
        applyMigration(AppDatabase.MIGRATION_1_2_SQL)
        applyMigration(AppDatabase.MIGRATION_1_2_SQL)
        applyMigration(AppDatabase.MIGRATION_2_3_SQL)
        applyMigration(AppDatabase.MIGRATION_2_3_SQL)
        applyMigration(AppDatabase.MIGRATION_3_4_SQL)
        applyMigration(AppDatabase.MIGRATION_3_4_SQL)
        applyMigration(AppDatabase.MIGRATION_4_5_SQL)
        applyMigration(AppDatabase.MIGRATION_4_5_SQL)
        applyMigration(AppDatabase.MIGRATION_5_6_SQL)
        applyMigration(AppDatabase.MIGRATION_5_6_SQL)
        applyMigration(AppDatabase.MIGRATION_6_7_SQL)
        applyMigration(AppDatabase.MIGRATION_6_7_SQL)

        assertTrue(connection.tableExists("saved_servers"))
        assertTrue(connection.tableExists("playlists"))
        assertTrue(connection.tableExists("downloads"))
        assertTrue(connection.tableExists("folder_media_status"))
        assertTrue(connection.tableExists("media_metadata_cache"))
        assertTrue(connection.tableExists("browser_bookmarks"))
    }

    @Test
    fun `batch IN queries work against playback_history and folder_media_status schemas`() {
        applyMigration(AppDatabase.MIGRATION_1_2_SQL)
        applyMigration(AppDatabase.MIGRATION_2_3_SQL)
        applyMigration(AppDatabase.MIGRATION_3_4_SQL)
        applyMigration(AppDatabase.MIGRATION_4_5_SQL)
        insertSampleHistoryRow()

        connection.prepareStatement(
            "INSERT INTO `folder_media_status` (folderKey, hasPlayableMedia, scanCompletedFully, lastCheckedAt, sourceKind) " +
                "VALUES (?, ?, ?, ?, ?)",
        ).use { stmt ->
            stmt.setString(1, "smb|nas|share|movies")
            stmt.setInt(2, 1)
            stmt.setInt(3, 1)
            stmt.setLong(4, 1_700_000_000_000L)
            stmt.setString(5, "smb")
            stmt.executeUpdate()
        }

        connection.prepareStatement(
            "SELECT historyKey FROM playback_history WHERE historyKey IN (?, ?)",
        ).use { stmt ->
            stmt.setString(1, "local::/sdcard/Movies/clip.mp4")
            stmt.setString(2, "missing")
            stmt.executeQuery().use { rs ->
                assertTrue(rs.next())
                assertEquals("local::/sdcard/Movies/clip.mp4", rs.getString("historyKey"))
                assertFalse(rs.next())
            }
        }

        connection.prepareStatement(
            "SELECT folderKey FROM folder_media_status WHERE folderKey IN (?, ?)",
        ).use { stmt ->
            stmt.setString(1, "smb|nas|share|movies")
            stmt.setString(2, "missing")
            stmt.executeQuery().use { rs ->
                assertTrue(rs.next())
                assertEquals("smb|nas|share|movies", rs.getString("folderKey"))
                assertFalse(rs.next())
            }
        }
    }
}
