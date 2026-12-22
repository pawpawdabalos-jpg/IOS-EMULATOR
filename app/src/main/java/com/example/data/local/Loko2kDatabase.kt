package com.example.data.local

import android.content.Context
import androidx.room.Database
import androidx.room.Room
import androidx.room.RoomDatabase

@Database(
    entities = [
        InstalledGameEntity::class,
        GameDataPackageEntity::class,
        DiagnosticLogEntity::class,
        EmulatorConfigEntity::class
    ],
    version = 1,
    exportSchema = false
)
abstract class Loko2kDatabase : RoomDatabase() {
    abstract fun installedGameDao(): InstalledGameDao
    abstract fun gameDataPackageDao(): GameDataPackageDao
    abstract fun diagnosticLogDao(): DiagnosticLogDao
    abstract fun emulatorConfigDao(): EmulatorConfigDao

    companion object {
        @Volatile
        private var instance: Loko2kDatabase? = null

        fun getInstance(context: Context): Loko2kDatabase {
            return instance ?: synchronized(this) {
                instance ?: Room.databaseBuilder(
                    context.applicationContext,
                    Loko2kDatabase::class.java,
                    "loko2k_emulator.db"
                ).build().also { instance = it }
            }
        }
    }
}
