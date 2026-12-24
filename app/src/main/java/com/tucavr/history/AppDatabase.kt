package com.tucavr.history

import android.content.Context
import androidx.room.Database
import androidx.room.Room
import androidx.room.RoomDatabase
import androidx.room.migration.Migration
import androidx.sqlite.db.SupportSQLiteDatabase
import com.tucavr.browser.data.BrowserBookmark
import com.tucavr.browser.data.BrowserBookmarkDao
import com.tucavr.download.Download
import com.tucavr.download.DownloadDao
import com.tucavr.environment.CustomEnvironment
import com.tucavr.environment.CustomEnvironmentDao
import com.tucavr.filebrowser.FolderMediaStatus
import com.tucavr.filebrowser.FolderMediaStatusDao
import com.tucavr.filebrowser.MediaMetadataCacheDao
import com.tucavr.filebrowser.MediaMetadataCacheEntry
import com.tucavr.network.SavedServer
import com.tucavr.network.SavedServerDao
import com.tucavr.playlist.Playlist
import com.tucavr.playlist.PlaylistDao
import com.tucavr.playlist.PlaylistItem

/**
 * Banco Room principal do aplicativo:
 * - Tabela `playback_history`: historico de reproducao (schema v1).
 * - Tabela `saved_servers`: servidores de rede salvos (schema v2, T11.1).
 * - Tabelas `playlists` e `playlist_items`: listas de reproducao (schema v3, T9.1).
 * - Tabela `downloads`: fila e historico de downloads offline (schema v4, Fase 0.4 Seção 4).
 * - Tabelas `folder_media_status` e `media_metadata_cache`: poda de pastas vazias e cache de
 *   metadados de mídia pra exibição rápida (schema v5).
 * - `browser_bookmarks` table: VR browser bookmarks/shortcuts (schema v6).
 * - `custom_environment` table: user-imported 3D environments (schema v7).
 * - Tabela `media_metadata_cache` com `tracksJson`, `tagsJson` e `fileSizeBytes` (schema v8).
 * - `downloads.sourceUri` no longer holds server credentials (schema v9).
 */
@Database(
    entities = [
        PlaybackHistory::class, SavedServer::class, Playlist::class, PlaylistItem::class, Download::class,
        FolderMediaStatus::class, MediaMetadataCacheEntry::class, BrowserBookmark::class,
        CustomEnvironment::class,
    ],
    version = 9,
    exportSchema = false,
)
abstract class AppDatabase : RoomDatabase() {
    abstract fun playbackHistoryDao(): PlaybackHistoryDao

    abstract fun savedServerDao(): SavedServerDao

    abstract fun playlistDao(): PlaylistDao

    abstract fun downloadDao(): DownloadDao

    abstract fun folderMediaStatusDao(): FolderMediaStatusDao

    abstract fun mediaMetadataCacheDao(): MediaMetadataCacheDao

    abstract fun browserBookmarkDao(): BrowserBookmarkDao

    abstract fun customEnvironmentDao(): CustomEnvironmentDao

    companion object {
        @Volatile
        private var instance: AppDatabase? = null

        // R-05 (PHASE-0.4-08-VERIFICACAO-PROFUNDA.md): o SQL bruto de cada migração vive numa
        // lista `internal` separada do objeto `Migration`, para poder ser exercido por
        // `AppDatabaseMigrationTest` (JVM, `org.xerial:sqlite-jdbc`) sem depender de
        // `SupportSQLiteDatabase`/Robolectric — o projeto evita Robolectric de propósito (ver
        // comentário em `app/build.gradle.kts` sobre os testes de `filebrowser`). O objeto
        // `Migration` real usado pelo Room em produção só itera essa lista chamando `execSQL`.
        internal val MIGRATION_1_2_SQL =
            listOf(
                """
                CREATE TABLE IF NOT EXISTS `saved_servers` (
                    `id` TEXT NOT NULL PRIMARY KEY,
                    `name` TEXT NOT NULL,
                    `protocol` TEXT NOT NULL,
                    `host` TEXT NOT NULL,
                    `port` INTEGER NOT NULL,
                    `path` TEXT NOT NULL,
                    `username` TEXT NOT NULL,
                    `domain` TEXT NOT NULL,
                    `isAutoDiscovered` INTEGER NOT NULL,
                    `lastConnectedAt` INTEGER,
                    `iconUrl` TEXT,
                    `extraJson` TEXT
                )
                """.trimIndent(),
            )

        internal val MIGRATION_2_3_SQL =
            listOf(
                """
                CREATE TABLE IF NOT EXISTS `playlists` (
                    `id` TEXT NOT NULL PRIMARY KEY,
                    `name` TEXT NOT NULL,
                    `createdAt` INTEGER NOT NULL,
                    `itemCount` INTEGER NOT NULL
                )
                """.trimIndent(),
                """
                CREATE TABLE IF NOT EXISTS `playlist_items` (
                    `id` TEXT NOT NULL PRIMARY KEY,
                    `playlistId` TEXT NOT NULL,
                    `mediaUri` TEXT NOT NULL,
                    `title` TEXT NOT NULL,
                    `durationMs` INTEGER NOT NULL,
                    `position` INTEGER NOT NULL,
                    `sourceType` TEXT NOT NULL,
                    FOREIGN KEY(`playlistId`) REFERENCES `playlists`(`id`) ON UPDATE NO ACTION ON DELETE CASCADE
                )
                """.trimIndent(),
                "CREATE INDEX IF NOT EXISTS `index_playlist_items_playlistId` ON `playlist_items` (`playlistId`)",
            )

        internal val MIGRATION_3_4_SQL =
            listOf(
                """
                CREATE TABLE IF NOT EXISTS `downloads` (
                    `id` TEXT NOT NULL PRIMARY KEY,
                    `sourceUri` TEXT NOT NULL,
                    `sourceType` TEXT NOT NULL,
                    `destinationPath` TEXT NOT NULL,
                    `displayName` TEXT NOT NULL,
                    `totalBytes` INTEGER NOT NULL,
                    `downloadedBytes` INTEGER NOT NULL,
                    `state` TEXT NOT NULL,
                    `createdAt` INTEGER NOT NULL,
                    `completedAt` INTEGER,
                    `errorMessage` TEXT,
                    `serverId` TEXT
                )
                """.trimIndent(),
                "CREATE INDEX IF NOT EXISTS `index_downloads_state` ON `downloads` (`state`)",
            )

        internal val MIGRATION_4_5_SQL =
            listOf(
                """
                CREATE TABLE IF NOT EXISTS `folder_media_status` (
                    `folderKey` TEXT NOT NULL PRIMARY KEY,
                    `hasPlayableMedia` INTEGER NOT NULL,
                    `scanCompletedFully` INTEGER NOT NULL,
                    `lastCheckedAt` INTEGER NOT NULL,
                    `sourceKind` TEXT NOT NULL
                )
                """.trimIndent(),
                """
                CREATE TABLE IF NOT EXISTS `media_metadata_cache` (
                    `mediaKey` TEXT NOT NULL PRIMARY KEY,
                    `container` TEXT NOT NULL,
                    `containerLong` TEXT NOT NULL,
                    `durationMs` INTEGER NOT NULL,
                    `bitRate` INTEGER NOT NULL,
                    `format3dIndex` INTEGER NOT NULL,
                    `detectionConfidence` INTEGER NOT NULL,
                    `videoWidth` INTEGER NOT NULL,
                    `videoHeight` INTEGER NOT NULL,
                    `videoCodec` TEXT NOT NULL,
                    `fetchedAt` INTEGER NOT NULL
                )
                """.trimIndent(),
            )

        internal val MIGRATION_5_6_SQL =
            listOf(
                """
                CREATE TABLE IF NOT EXISTS `browser_bookmarks` (
                    `id` INTEGER PRIMARY KEY AUTOINCREMENT NOT NULL,
                    `title` TEXT NOT NULL,
                    `url` TEXT NOT NULL,
                    `favicon_url` TEXT,
                    `display_order` INTEGER NOT NULL,
                    `is_preset` INTEGER NOT NULL,
                    `created_at_ms` INTEGER NOT NULL
                )
                """.trimIndent(),
            )

        internal val MIGRATION_6_7_SQL =
            listOf(
                """
                CREATE TABLE IF NOT EXISTS `custom_environment` (
                    `id` TEXT NOT NULL PRIMARY KEY,
                    `name` TEXT NOT NULL,
                    `created_at_ms` INTEGER NOT NULL
                )
                """.trimIndent(),
            )

        internal val MIGRATION_7_8_SQL =
            listOf(
                "ALTER TABLE `media_metadata_cache` ADD COLUMN `tracksJson` TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE `media_metadata_cache` ADD COLUMN `tagsJson` TEXT NOT NULL DEFAULT ''",
                "ALTER TABLE `media_metadata_cache` ADD COLUMN `fileSizeBytes` INTEGER NOT NULL DEFAULT 0",
            )

        // Up to v8 `sourceUri` was the internal URI, with the password or private key of the server in
        // plain text. An unfinished download has no other record of its origin, so it cannot resume.
        internal val MIGRATION_8_9_SQL =
            listOf(
                """
                UPDATE `downloads`
                SET `sourceUri` = '',
                    `state` = CASE WHEN `state` = 'COMPLETED' THEN `state` ELSE 'FAILED' END
                WHERE `sourceType` IN ('SMB', 'FTP', 'SFTP', 'NFS', 'WEBDAV')
                """.trimIndent(),
            )

        val MIGRATION_1_2 =
            object : Migration(1, 2) {
                override fun migrate(db: SupportSQLiteDatabase) {
                    MIGRATION_1_2_SQL.forEach { db.execSQL(it) }
                }
            }

        val MIGRATION_2_3 =
            object : Migration(2, 3) {
                override fun migrate(db: SupportSQLiteDatabase) {
                    MIGRATION_2_3_SQL.forEach { db.execSQL(it) }
                }
            }

        val MIGRATION_3_4 =
            object : Migration(3, 4) {
                override fun migrate(db: SupportSQLiteDatabase) {
                    MIGRATION_3_4_SQL.forEach { db.execSQL(it) }
                }
            }

        val MIGRATION_4_5 =
            object : Migration(4, 5) {
                override fun migrate(db: SupportSQLiteDatabase) {
                    MIGRATION_4_5_SQL.forEach { db.execSQL(it) }
                }
            }

        val MIGRATION_5_6 =
            object : Migration(5, 6) {
                override fun migrate(db: SupportSQLiteDatabase) {
                    MIGRATION_5_6_SQL.forEach { db.execSQL(it) }
                    seedDefaultPresets(db)
                }
            }

        val MIGRATION_6_7 =
            object : Migration(6, 7) {
                override fun migrate(db: SupportSQLiteDatabase) {
                    MIGRATION_6_7_SQL.forEach { db.execSQL(it) }
                }
            }

        val MIGRATION_7_8 =
            object : Migration(7, 8) {
                override fun migrate(db: SupportSQLiteDatabase) {
                    MIGRATION_7_8_SQL.forEach { db.execSQL(it) }
                }
            }

        val MIGRATION_8_9 =
            object : Migration(8, 9) {
                override fun migrate(db: SupportSQLiteDatabase) {
                    MIGRATION_8_9_SQL.forEach { db.execSQL(it) }
                }
            }

        val DEFAULT_PRESETS =
            listOf(
                BrowserBookmark(
                    title = "YouTube",
                    url = "https://www.youtube.com",
                    faviconUrl = "https://www.youtube.com/favicon.ico",
                    displayOrder = 0,
                    isPreset = true,
                ),
                BrowserBookmark(
                    title = "Netflix",
                    url = "https://www.netflix.com",
                    faviconUrl = "https://assets.nflxext.com/us/ffe/siteui/common/icons/nficon2016.ico",
                    displayOrder = 1,
                    isPreset = true,
                ),
                BrowserBookmark(
                    title = "Disney+",
                    url = "https://www.disneyplus.com",
                    faviconUrl = "https://www.disneyplus.com/favicon.ico",
                    displayOrder = 2,
                    isPreset = true,
                ),
                BrowserBookmark(
                    title = "Prime Video",
                    url = "https://www.primevideo.com",
                    faviconUrl = "https://www.primevideo.com/favicon.ico",
                    displayOrder = 3,
                    isPreset = true,
                ),
                BrowserBookmark(
                    title = "Twitch",
                    url = "https://www.twitch.tv",
                    faviconUrl = "https://static.twitchcdn.net/assets/favicon-32x32-v2.png",
                    displayOrder = 4,
                    isPreset = true,
                ),
            )

        internal const val INSERT_PRESET_SQL =
            "INSERT INTO browser_bookmarks (title, url, favicon_url, display_order, is_preset, created_at_ms) " +
                "VALUES (?, ?, ?, ?, ?, ?)"

        // Única fonte da semente: roda dentro da transação de criação/migração, então não há corrida
        // com o Flow do manager nem reinserção depois que o usuário apaga os atalhos.
        internal fun seedDefaultPresets(db: SupportSQLiteDatabase) {
            DEFAULT_PRESETS.forEach { preset ->
                db.execSQL(
                    INSERT_PRESET_SQL,
                    arrayOf<Any?>(
                        preset.title,
                        preset.url,
                        preset.faviconUrl,
                        preset.displayOrder,
                        if (preset.isPreset) 1 else 0,
                        preset.createdAtMs,
                    ),
                )
            }
        }

        fun getInstance(context: Context): AppDatabase =
            instance ?: synchronized(this) {
                instance ?: Room.databaseBuilder(
                    context.applicationContext,
                    AppDatabase::class.java,
                    "vrplayer_history.db",
                )
                    .addMigrations(
                        MIGRATION_1_2,
                        MIGRATION_2_3,
                        MIGRATION_3_4,
                        MIGRATION_4_5,
                        MIGRATION_5_6,
                        MIGRATION_6_7,
                        MIGRATION_7_8,
                        MIGRATION_8_9,
                    )
                    .addCallback(
                        object : Callback() {
                            override fun onCreate(db: SupportSQLiteDatabase) {
                                super.onCreate(db)
                                seedDefaultPresets(db)
                            }
                        },
                    )
                    .build()
                    .also { instance = it }
            }
    }
}
