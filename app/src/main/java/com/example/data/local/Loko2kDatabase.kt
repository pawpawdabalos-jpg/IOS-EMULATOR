package com.example.data.local

import android.content.Context
import androidx.room.Database
import androidx.room.Room
import androidx.room.RoomDatabase
import androidx.room.migration.Migration
import androidx.sqlite.db.SupportSQLiteDatabase

@Database(
    entities = [
        InstalledGameEntity::class,
        GameDataPackageEntity::class,
        DiagnosticLogEntity::class,
        EmulatorConfigEntity::class,
        IpswFirmwareEntity::class
    ],
    version = 3,
    exportSchema = false
)
abstract class Loko2kDatabase : RoomDatabase() {
    abstract fun installedGameDao(): InstalledGameDao
    abstract fun gameDataPackageDao(): GameDataPackageDao
    abstract fun diagnosticLogDao(): DiagnosticLogDao
    abstract fun emulatorConfigDao(): EmulatorConfigDao
    abstract fun ipswFirmwareDao(): IpswFirmwareDao

    companion object {
        @Volatile
        private var instance: Loko2kDatabase? = null

        private val MIGRATION_1_2 = object : Migration(1, 2) {
            override fun migrate(db: SupportSQLiteDatabase) {
                db.execSQL(
                    """
                    CREATE TABLE IF NOT EXISTS `ipsw_firmware` (
                        `id` TEXT NOT NULL,
                        `fileName` TEXT NOT NULL,
                        `iosVersion` TEXT NOT NULL,
                        `buildVersion` TEXT NOT NULL,
                        `supportedDevicesJoined` TEXT NOT NULL,
                        `manifestFormat` TEXT NOT NULL,
                        `archiveSizeBytes` INTEGER NOT NULL,
                        `entryCount` INTEGER NOT NULL,
                        `kernelCacheName` TEXT NOT NULL,
                        `dmgImagesJoined` TEXT NOT NULL,
                        `hasAeaEncryptedDmg` INTEGER NOT NULL,
                        `hasBuildManifest` INTEGER NOT NULL,
                        `hasRestorePlist` INTEGER NOT NULL,
                        `hasDeviceTree` INTEGER NOT NULL,
                        `metadataDirPath` TEXT NOT NULL,
                        `compatibilityStatus` TEXT NOT NULL,
                        `importedAtEpochMs` INTEGER NOT NULL,
                        PRIMARY KEY(`id`)
                    )
                    """.trimIndent()
                )
            }
        }

        private val MIGRATION_2_3 = object : Migration(2, 3) {
            override fun migrate(db: SupportSQLiteDatabase) {
                db.execSQL(
                    "ALTER TABLE `emulator_config` ADD COLUMN `networkMode` TEXT NOT NULL DEFAULT 'OFFLINE'"
                )
            }
        }

        fun getInstance(context: Context): Loko2kDatabase {
            return instance ?: synchronized(this) {
                instance ?: Room.databaseBuilder(
                    context.applicationContext,
                    Loko2kDatabase::class.java,
                    "loko2k_emulator.db"
                )
                    .addMigrations(MIGRATION_1_2, MIGRATION_2_3)
                    .build()
                    .also { instance = it }
            }
        }
    }
}
