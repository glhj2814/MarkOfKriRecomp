param(
    [Parameter(Mandatory=$true)][string]$ExpectedIdentity,
    [Parameter(Mandatory=$true)][string]$ExpectedSid,
    [Parameter(Mandatory=$true)][string]$PayloadBase64
)
$ErrorActionPreference = 'Stop'

try {
    $wi = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($wi)
    $groups = @($wi.Groups | ForEach-Object { $_.Value })

    $groupSid = 'S-1-5-21-652665854-2964892492-2975045138-1005'
    $adminSid = 'S-1-5-32-544'

    $identityOK = ($wi.Name -ieq $ExpectedIdentity)
    $sidOK = ($wi.User.Value -eq $ExpectedSid)
    $groupOK = ($groups -contains $groupSid)
    $adminSidPresent = ($groups -contains $adminSid)
    $isAdmin = $principal.IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator
    )

    Write-Output 'WORKER_TOKEN_AUDIT_BEGIN'
    Write-Output ('WORKER_IDENTITY=' + $wi.Name)
    Write-Output ('WORKER_SID=' + $wi.User.Value)
    Write-Output ('EXPECTED_IDENTITY_MATCH=' + $identityOK)
    Write-Output ('EXPECTED_SID_MATCH=' + $sidOK)
    Write-Output ('SANDBOX_GROUP_PRESENT=' + $groupOK)
    Write-Output ('ADMINISTRATORS_SID_PRESENT=' + $adminSidPresent)
    Write-Output ('IS_ADMINISTRATOR=' + $isAdmin)
    Write-Output ('WORKER_PID=' + $PID)

    if (-not ($identityOK -and $sidOK -and $groupOK -and
              (-not $adminSidPresent) -and (-not $isAdmin))) {
        Write-Output 'WORKER_GATE=BLOCKED'
        exit 21
    }

    Write-Output 'WORKER_GATE=PASS'

    $json = [Text.Encoding]::UTF8.GetString(
        [Convert]::FromBase64String($PayloadBase64)
    )
    $payload = ConvertFrom-Json -InputObject $json

    if (-not (Test-Path -LiteralPath $payload.FilePath -PathType Leaf)) {
        throw 'Target executable does not exist.'
    }
    if (-not (Test-Path -LiteralPath $payload.WorkingDirectory -PathType Container)) {
        throw 'Target working directory does not exist.'
    }

    # Launch the target as a child of this already-verified worker.
    # Redirect its streams through the worker to the parent process.
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $payload.FilePath
    $psi.Arguments = $payload.Arguments
    $psi.WorkingDirectory = $payload.WorkingDirectory
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true

    $target = New-Object System.Diagnostics.Process
    $target.StartInfo = $psi

    Write-Output 'TARGET_START_REQUESTED'
    if (-not $target.Start()) {
        throw 'Target process failed to start.'
    }

    $stdoutTask = $target.StandardOutput.ReadToEndAsync()
    $stderrTask = $target.StandardError.ReadToEndAsync()
    $target.WaitForExit()

    $stdout = $stdoutTask.Result
    $stderr = $stderrTask.Result

    Write-Output ('TARGET_PID=' + $target.Id)
    Write-Output ('TARGET_EXIT_CODE=' + $target.ExitCode)
    Write-Output 'TARGET_STDOUT_BEGIN'
    if ($stdout) { Write-Output $stdout }
    Write-Output 'TARGET_STDOUT_END'
    Write-Output 'TARGET_STDERR_BEGIN'
    if ($stderr) { Write-Output $stderr }
    Write-Output 'TARGET_STDERR_END'

    if ($target.ExitCode -ne 0) {
        Write-Output 'TARGET_RESULT=NONZERO_EXIT'
        exit 22
    }

    Write-Output 'TARGET_RESULT=PASS'
    exit 0
}
catch {
    [Console]::Error.WriteLine(('WORKER_ERROR=' + $_.Exception.Message))
    exit 30
}
