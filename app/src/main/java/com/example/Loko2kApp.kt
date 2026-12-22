package com.example

import android.app.Application
import com.example.core.diagnostics.SystemDiagnostics
import com.example.core.installer.GameDataManager
import com.example.core.installer.IpaInstaller
import com.example.core.installer.IpswInspector
import com.example.core.storage.StorageLayout
import com.example.data.local.Loko2kDatabase
import com.example.data.repository.EmulatorRepository

class Loko2kApp : Application() {
    lateinit var repository: EmulatorRepository
        private set

    override fun onCreate() {
        super.onCreate()
        val db = Loko2kDatabase.getInstance(this)
        val storageLayout = StorageLayout(this)
        val ipaInstaller = IpaInstaller(this, storageLayout)
        val ipswInspector = IpswInspector(this, storageLayout)
        val dataManager = GameDataManager(this, storageLayout)
        val diagnostics = SystemDiagnostics(this, storageLayout)
        repository = EmulatorRepository(db, storageLayout, ipaInstaller, ipswInspector, dataManager, diagnostics)
    }
}
