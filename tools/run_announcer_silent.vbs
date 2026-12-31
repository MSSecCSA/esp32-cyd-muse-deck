' Zero-flash silent launcher for Windows Task Scheduler (CYD-Hourly-Announcer)
Dim fso, scriptDir, psScript, sh
Set fso = CreateObject("Scripting.FileSystemObject")
scriptDir = fso.GetParentFolderName(WScript.ScriptFullName)
psScript = fso.BuildPath(scriptDir, "run_announcer_hidden.ps1")
Set sh = CreateObject("WScript.Shell")
sh.Run "powershell.exe -NoProfile -NonInteractive -WindowStyle Hidden -ExecutionPolicy Bypass -File """ & psScript & """", 0, False
