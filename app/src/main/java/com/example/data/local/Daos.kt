package com.example.data.local

import androidx.room.Dao
import androidx.room.Insert
import androidx.room.OnConflictStrategy
import androidx.room.Query
import androidx.room.Update
import kotlinx.coroutines.flow.Flow

@Dao
interface InstalledGameDao {
    @Query("SELECT * FROM installed_games ORDER BY installedAtEpochMs DESC")
    fun observeAll(): Flow<List<InstalledGameEntity>>

    @Query("SELECT * FROM installed_games ORDER BY installedAtEpochMs DESC")
    suspend fun getAllOnce(): List<InstalledGameEntity>

    @Query("SELECT * FROM installed_games WHERE id = :id LIMIT 1")
    fun observeById(id: String): Flow<InstalledGameEntity?>

    @Query("SELECT * FROM installed_games WHERE id = :id LIMIT 1")
    suspend fun getById(id: String): InstalledGameEntity?

    @Insert(onConflict = OnConflictStrategy.REPLACE)
    suspend fun upsert(game: InstalledGameEntity)

    @Update
    suspend fun update(game: InstalledGameEntity)

    @Query("DELETE FROM installed_games WHERE id = :id")
    suspend fun deleteById(id: String)
}

@Dao
interface GameDataPackageDao {
    @Query("SELECT * FROM game_data_packages ORDER BY importedAtEpochMs DESC")
    fun observeAll(): Flow<List<GameDataPackageEntity>>

    @Query("SELECT * FROM game_data_packages WHERE gameId = :gameId ORDER BY importedAtEpochMs DESC")
    fun observeForGame(gameId: String): Flow<List<GameDataPackageEntity>>

    @Insert(onConflict = OnConflictStrategy.REPLACE)
    suspend fun insert(pkg: GameDataPackageEntity)

    @Query("DELETE FROM game_data_packages WHERE gameId = :gameId")
    suspend fun deleteForGame(gameId: String)

    @Query("DELETE FROM game_data_packages WHERE id = :id")
    suspend fun deleteById(id: Long)
}

@Dao
interface DiagnosticLogDao {
    @Query("SELECT * FROM diagnostic_logs ORDER BY timestampEpochMs DESC LIMIT 500")
    fun observeRecent(): Flow<List<DiagnosticLogEntity>>

    @Query("SELECT * FROM diagnostic_logs WHERE gameId = :gameId ORDER BY timestampEpochMs DESC LIMIT 200")
    fun observeForGame(gameId: String): Flow<List<DiagnosticLogEntity>>

    @Insert
    suspend fun insert(entry: DiagnosticLogEntity)

    @Query("DELETE FROM diagnostic_logs")
    suspend fun clearAll()
}

@Dao
interface EmulatorConfigDao {
    @Query("SELECT * FROM emulator_config WHERE id = 1 LIMIT 1")
    fun observeConfig(): Flow<EmulatorConfigEntity?>

    @Query("SELECT * FROM emulator_config WHERE id = 1 LIMIT 1")
    suspend fun getConfig(): EmulatorConfigEntity?

    @Insert(onConflict = OnConflictStrategy.REPLACE)
    suspend fun upsert(config: EmulatorConfigEntity)
}

@Dao
interface IpswFirmwareDao {
    @Query("SELECT * FROM ipsw_firmware ORDER BY importedAtEpochMs DESC")
    fun observeAll(): Flow<List<IpswFirmwareEntity>>

    @Insert(onConflict = OnConflictStrategy.REPLACE)
    suspend fun upsert(firmware: IpswFirmwareEntity)

    @Query("DELETE FROM ipsw_firmware WHERE id = :id")
    suspend fun deleteById(id: String)
}
