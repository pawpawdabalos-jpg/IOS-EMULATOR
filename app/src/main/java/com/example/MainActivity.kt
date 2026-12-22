package com.example

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.lifecycle.viewmodel.compose.viewModel
import com.example.ui.EmulatorViewModel
import com.example.ui.Loko2kRootApp
import com.example.ui.theme.Loko2kTheme

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        val app = application as Loko2kApp
        setContent {
            Loko2kTheme {
                val vm: EmulatorViewModel = viewModel(
                    factory = EmulatorViewModel.Factory(app.repository)
                )
                Loko2kRootApp(viewModel = vm)
            }
        }
    }
}
