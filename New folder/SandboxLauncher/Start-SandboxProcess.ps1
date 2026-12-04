param(
    [Parameter(Mandatory=$true)]
    [ValidateSet('Offline','Online')]
    [string]$Account,
    [Parameter(Mandatory=$true)][string]$FilePath,
    [string]$Arguments = '',
    [string]$WorkingDirectory = 'D:\AgentWorkspaces\MarkOfKriRecomp'
)
$ErrorActionPreference = 'Stop'

$accounts = @{
    Offline = @{
        Name = 'RGBEASTY\CodexSandboxOffline'
        Sid = 'S-1-5-21-652665854-2964892492-2975045138-1006'
    }
    Online = @{
        Name = 'RGBEASTY\CodexSandboxOnline'
        Sid = 'S-1-5-21-652665854-2964892492-2975045138-1007'
    }
}

$selected = $accounts[$Account]
$root = 'D:\Games\MarkOfKriRecomp\audits\ColibriWorkflow\SandboxLauncher'
$worker = Join-Path $root 'SandboxWorker.ps1'
$expectedWorkerHash = '1B6E6AD1C776EFAABAAD7EB5D0BFFAF063F586C9B06C84DB833157B0A2F21A49'

if (-not (Test-Path -LiteralPath $worker -PathType Leaf)) {
    throw 'Protected worker script is missing.'
}

$actualWorkerHash = (Get-FileHash -LiteralPath $worker -Algorithm SHA256).Hash
if ($actualWorkerHash -ne $expectedWorkerHash) {
    throw 'Worker SHA-256 mismatch. Refusing to launch.'
}

if (-not (Test-Path -LiteralPath $FilePath -PathType Leaf)) {
    throw "Executable not found: $FilePath"
}
if (-not (Test-Path -LiteralPath $WorkingDirectory -PathType Container)) {
    throw "Working directory not found: $WorkingDirectory"
}

$payload = @{
    FilePath = (Resolve-Path -LiteralPath $FilePath).Path
    Arguments = $Arguments
    WorkingDirectory = (Resolve-Path -LiteralPath $WorkingDirectory).Path
} | ConvertTo-Json -Compress

$encoded = [Convert]::ToBase64String(
    [Text.Encoding]::UTF8.GetBytes($payload)
)

$credential = Get-Credential -UserName $selected.Name `
    -Message "Enter the current password for $($selected.Name). It will not be saved."

$process = $null
try {
    $parts = $selected.Name.Split('\',2)
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = Join-Path $PSHOME 'powershell.exe'
    $psi.Arguments = '-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' +
        $worker + '" -ExpectedIdentity "' + $selected.Name +
        '" -ExpectedSid "' + $selected.Sid +
        '" -PayloadBase64 "' + $encoded + '"'
    $psi.WorkingDirectory = $WorkingDirectory
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.UserName = $parts[1]
    $psi.Domain = $parts[0]
    $psi.Password = $credential.Password
    $psi.LoadUserProfile = $true

    $process = New-Object System.Diagnostics.Process
    $process.StartInfo = $psi

    if (-not $process.Start()) {
        throw 'Windows did not start the sandbox worker.'
    }

    $stdoutTask = $process.StandardOutput.ReadToEndAsync()
    $stderrTask = $process.StandardError.ReadToEndAsync()
    $process.WaitForExit()

    $stdout = $stdoutTask.Result
    $stderr = $stderrTask.Result

    Write-Output '========== PARENT CAPTURED WORKER OUTPUT =========='
    if ($stdout) { Write-Output $stdout }
    if ($stderr) {
        Write-Output '========== WORKER STANDARD ERROR =========='
        Write-Output $stderr
    }
    Write-Output ('WORKER_PROCESS_EXIT_CODE=' + $process.ExitCode)
    Write-Output ('WORKER_PROCESS_ID=' + $process.Id)

    if ($process.ExitCode -ne 0) {
        throw "Worker failed with exit code $($process.ExitCode)."
    }
    if ($stdout -notmatch '(?m)^WORKER_GATE=PASS\s*$') {
        throw 'Worker token gate marker missing. Refusing success.'
    }
    if ($stdout -notmatch '(?m)^TARGET_RESULT=PASS\s*$') {
        throw 'Target success marker missing.'
    }
    if ($stdout -notmatch [regex]::Escape('WORKER_IDENTITY=' + $selected.Name)) {
        throw 'Worker identity did not match the selected account.'
    }
    if ($stdout -notmatch [regex]::Escape('WORKER_SID=' + $selected.Sid)) {
        throw 'Worker SID did not match the selected account.'
    }

    Write-Output 'PARENT_VERIFICATION=PASS'
}
finally {
    if ($process) { $process.Dispose() }
    if ($credential -and $credential.Password) {
        $credential.Password.Dispose()
    }
}
