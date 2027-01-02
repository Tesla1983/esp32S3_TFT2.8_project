package com.tesla.envtelemetry

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.OutlinedTextFieldDefaults
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

private val SettingsBg = Color(0xFF07140B)
private val SettingsMain = Color(0xFF5DFF8A)
private val SettingsDim = Color(0xFF2C9A52)
private val SettingsWarn = Color(0xFFFFD54F)

@Composable
fun SettingsScreen(
    currentHost: String,
    onSave: (String) -> Boolean,
    onBack: () -> Unit,
) {
    var input by remember { mutableStateOf(currentHost) }
    var error by remember { mutableStateOf<String?>(null) }
    Column(
        modifier = Modifier
            .fillMaxSize()
            .background(SettingsBg)
            .verticalScroll(rememberScrollState())
            .padding(16.dp),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.Center,
    ) {
        Text(
            "设备地址设置",
            color = SettingsMain,
            fontFamily = FontFamily.Monospace,
            fontSize = 20.sp,
            fontWeight = FontWeight.Bold,
        )
        Spacer(Modifier.height(20.dp))
        OutlinedTextField(
            value = input,
            onValueChange = {
                input = it
                error = null
            },
            label = { Text("主机地址", fontFamily = FontFamily.Monospace, fontSize = 13.sp) },
            singleLine = true,
            modifier = Modifier.fillMaxWidth(),
            textStyle = androidx.compose.ui.text.TextStyle(
                color = SettingsMain,
                fontFamily = FontFamily.Monospace,
                fontSize = 15.sp,
            ),
            colors = OutlinedTextFieldDefaults.colors(
                focusedTextColor = SettingsMain,
                unfocusedTextColor = SettingsMain,
                focusedBorderColor = SettingsMain,
                unfocusedBorderColor = SettingsDim,
                focusedLabelColor = SettingsMain,
                unfocusedLabelColor = SettingsDim,
                cursorColor = SettingsMain,
            ),
        )
        error?.let {
            Spacer(Modifier.height(8.dp))
            Text(it, color = SettingsWarn, fontFamily = FontFamily.Monospace, fontSize = 12.sp)
        }
        Spacer(Modifier.height(10.dp))
        Text(
            "仅允许 .local 或私有 IPv4（NSC 白名单 192.168.1.5），端口固定 80；\n拒绝路径、查询、用户名与公网地址。",
            color = SettingsDim,
            fontFamily = FontFamily.Monospace,
            fontSize = 11.sp,
            textAlign = TextAlign.Center,
        )
        Spacer(Modifier.height(18.dp))
        TextButton(onClick = {
            if (onSave(input)) onBack() else error = "地址不合法，未保存"
        }) {
            Text("保存并连接", color = SettingsMain, fontFamily = FontFamily.Monospace, fontSize = 14.sp)
        }
        TextButton(onClick = onBack) {
            Text("返回", color = SettingsDim, fontFamily = FontFamily.Monospace, fontSize = 13.sp)
        }
        Spacer(Modifier.height(14.dp))
        Text("M1 · dev/正式配置独立", color = SettingsDim, fontFamily = FontFamily.Monospace, fontSize = 11.sp)
    }
}
