$ErrorActionPreference = 'Stop'
$started = Get-Date
$timer = [Diagnostics.Stopwatch]::StartNew()
$launcher = 'D:\Games\MarkOfKriRecomp\audits\ColibriWorkflow\SandboxLauncher\Start-SandboxProcess.ps1'
$runDir = 'D:\Games\MarkOfKriRecomp\audits\ColibriWorkflow\runs\' +
    (Get-Date -Format 'yyyyMMdd_HHmmss') + '_PHASE1AN_VALIDATION'
New-Item -ItemType Directory -Force -Path $runDir | Out-Null
$report = Join-Path $runDir 'PHASE1AN_VALIDATION_REPORT.txt'
$log = New-Object System.Collections.Generic.List[string]
$log.Add('========== PHASE 1AN SANDBOX LAUNCHER VALIDATION ==========')
$log.Add(('Started: ' + $started))
$log.Add('Scope: identity-verified whoami.exe tests only.')
$log.Add('No agents, models, builds, ACL changes, or account changes.')

foreach ($account in @('Offline','Online')) {
    $log.Add(('--- ' + $account + ' ---'))
    try {
        $output = & $launcher -Account $account `
            -FilePath "$env:WINDIR\System32\whoami.exe" `
            -Arguments '/all' `
            -WorkingDirectory 'D:\AgentWorkspaces\MarkOfKriRecomp' 2>&1
        foreach ($line in $output) { $log.Add([string]$line) }
        $log.Add(($account + '_VALIDATION: PASS'))
    }
    catch {
        $log.Add(($account + '_VALIDATION: FAIL'))
        $log.Add(('ERROR: ' + $_.Exception.Message))
    }
}
$timer.Stop()
$log.Add(('ACTUAL_DURATION_SECONDS: ' + [math]::Round($timer.Elapsed.TotalSeconds,2)))
$log.Add(('REPORT_PATH: ' + $report))
$log | Set-Content -LiteralPath $report -Encoding UTF8
Get-Content -LiteralPath $report
try {
    Get-Content -LiteralPath $report -Raw | Set-Clipboard
    Write-Host 'CLIPBOARD: COPIED'
} catch {
    Write-Host ('CLIPBOARD: FAILED - ' + $_.Exception.Message)
}
