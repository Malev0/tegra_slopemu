function Connect-OunceQmp {
    param([int]$Port)

    $client = New-Object System.Net.Sockets.TcpClient
    try {
        $client.Connect("127.0.0.1", $Port)
        $stream = $client.GetStream()
        $stream.ReadTimeout = 5000
        $writer = New-Object System.IO.StreamWriter($stream)
        $writer.AutoFlush = $true
        $qmp = @{
            Client = $client
            Reader = New-Object System.IO.StreamReader($stream)
            Writer = $writer
        }
        $greeting = $qmp.Reader.ReadLine()
        if ($null -eq $greeting -or -not ($greeting | ConvertFrom-Json).QMP) {
            throw "Invalid QMP greeting on port $Port"
        }
        $null = Invoke-OunceQmp $qmp "qmp_capabilities"
        return $qmp
    } catch {
        $client.Dispose()
        throw
    }
}

function Invoke-OunceQmp {
    param($Qmp, [string]$Command, [hashtable]$Arguments = @{})

    $request = @{ execute = $Command; arguments = $Arguments } | ConvertTo-Json -Compress
    $Qmp.Writer.WriteLine($request)
    while ($null -ne ($line = $Qmp.Reader.ReadLine())) {
        $reply = $line | ConvertFrom-Json
        if ($reply.PSObject.Properties["error"]) {
            throw "QMP $Command failed. $($reply.error.desc)"
        }
        if ($reply.PSObject.Properties["return"]) {
            return $reply.return
        }
    }
    throw "QMP disconnected while waiting for $Command"
}

function Wait-OunceMigration {
    param($Qmp, [datetime]$Deadline)

    while ((Get-Date) -lt $Deadline) {
        $migration = Invoke-OunceQmp $Qmp "query-migrate"
        switch ($migration.status) {
            "completed" { return $migration }
            "failed" { throw "Migration failed. $($migration.'error-desc')" }
            "cancelled" { throw "Migration was cancelled" }
        }
        Start-Sleep -Milliseconds 250
    }
    throw "Timed out waiting for migration to finish"
}
