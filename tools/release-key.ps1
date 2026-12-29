<#
.SYNOPSIS
    Create, back up, restore and use the release signing key.

.DESCRIPTION
    Nodes only install an update whose SHA256SUMS carries a valid signature from
    this key (setup-digiasset.ps1, node\update-binaries.ps1, node\update-node.ps1
    hold the public half). SHA256SUMS lists the hash of every release file, so
    one signature covers the exes, web.zip and the scripts. Without the
    signature, anyone able to replace files on a GitHub release (a stolen GitHub
    token, a compromised account) could push code that every node runs as
    SYSTEM; with it, they also need this key.

    The private key never goes into the repo. It is kept in your Windows profile,
    encrypted with DPAPI so only your account on this PC can read it:
        %USERPROFILE%\.digiasset-release\signing-key.dpapi
    Keep an offline backup (-Backup): lose the key and you can no longer publish
    updates that existing nodes accept. They would need setup re-run by hand
    with a script that carries the new public key.

    Actions:
      -New              Make a new key pair (refuses if one exists). Prints the
                        public key to paste into the scripts ($ReleasePublicKey).
      -Backup <file>    Write the private key, encrypted with a password you type,
                        to <file>. Put it on a USB stick / password manager.
      -Restore <file>   Load a -Backup file into this PC's profile.
      -Public           Print the public key.
      -Sign <file>      Write <file>.sig (base64 RSA-SHA256 over the file's bytes).
                        Refuses unless all three scripts carry the same public key
                        and it matches the private key.
      -Verify <file>    Check <file>.sig against the public key in the scripts.
      -CheckKeys        Only check that setup-digiasset.ps1, node\update-binaries.ps1
                        and node\update-node.ps1 carry the same $ReleasePublicKey.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\tools\release-key.ps1 -Sign .\release-staging\SHA256SUMS
#>
[CmdletBinding(DefaultParameterSetName = 'Public')]
param(
    [Parameter(ParameterSetName = 'New')][switch]$New,
    [Parameter(ParameterSetName = 'Backup')][string]$Backup,
    [Parameter(ParameterSetName = 'Restore')][string]$Restore,
    [Parameter(ParameterSetName = 'Public')][switch]$Public,
    [Parameter(ParameterSetName = 'Sign')][string]$Sign,
    [Parameter(ParameterSetName = 'Verify')][string]$Verify,
    [Parameter(ParameterSetName = 'CheckKeys')][switch]$CheckKeys
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Security

$KeyDir  = Join-Path $env:USERPROFILE '.digiasset-release'
$KeyFile = Join-Path $KeyDir 'signing-key.dpapi'
$RepoRoot = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)

function Save-PrivateXml([string]$xml) {
    New-Item -ItemType Directory -Force -Path $KeyDir | Out-Null
    $enc = [Security.Cryptography.ProtectedData]::Protect([Text.Encoding]::UTF8.GetBytes($xml), $null,
                                                         [Security.Cryptography.DataProtectionScope]::CurrentUser)
    [IO.File]::WriteAllBytes($KeyFile, $enc)
    # Only this account (and SYSTEM/Administrators) may even read the encrypted blob.
    $me = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    icacls $KeyDir /inheritance:r /grant:r "*${me}:(OI)(CI)(F)" '*S-1-5-18:(OI)(CI)(F)' '*S-1-5-32-544:(OI)(CI)(F)' 2>&1 | Out-Null
}
function Get-PrivateXml {
    if (-not (Test-Path $KeyFile)) { throw "No signing key on this PC ($KeyFile). Run -New, or -Restore a backup." }
    $dec = [Security.Cryptography.ProtectedData]::Unprotect([IO.File]::ReadAllBytes($KeyFile), $null,
                                                           [Security.Cryptography.DataProtectionScope]::CurrentUser)
    return [Text.Encoding]::UTF8.GetString($dec)
}
function Get-Rsa([string]$xml) {
    $rsa = New-Object Security.Cryptography.RSACryptoServiceProvider
    $rsa.PersistKeyInCsp = $false
    $rsa.FromXmlString($xml)
    return $rsa
}
# AES-256 over the private key XML, key from PBKDF2(password, 200k rounds).
function Protect-WithPassword([string]$xml, [Security.SecureString]$pw) {
    $plain = [Runtime.InteropServices.Marshal]::PtrToStringBSTR([Runtime.InteropServices.Marshal]::SecureStringToBSTR($pw))
    $salt = New-Object byte[] 16; [Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($salt)
    $kdf = New-Object Security.Cryptography.Rfc2898DeriveBytes($plain, $salt, 200000)
    $aes = [Security.Cryptography.Aes]::Create(); $aes.Key = $kdf.GetBytes(32); $aes.GenerateIV()
    $ct = $aes.CreateEncryptor().TransformFinalBlock([Text.Encoding]::UTF8.GetBytes($xml), 0, [Text.Encoding]::UTF8.GetByteCount($xml))
    $mac = (New-Object Security.Cryptography.HMACSHA256(,$kdf.GetBytes(32))).ComputeHash($aes.IV + $ct)
    return "DIGIASSET-RELEASE-KEY-1`n" + [Convert]::ToBase64String($salt) + "`n" + [Convert]::ToBase64String($aes.IV) + "`n" +
           [Convert]::ToBase64String($ct) + "`n" + [Convert]::ToBase64String($mac) + "`n"
}
function Unprotect-WithPassword([string]$text, [Security.SecureString]$pw) {
    $l = $text -split "`r?`n"
    if ($l[0] -ne 'DIGIASSET-RELEASE-KEY-1') { throw 'Not a release key backup file.' }
    $plain = [Runtime.InteropServices.Marshal]::PtrToStringBSTR([Runtime.InteropServices.Marshal]::SecureStringToBSTR($pw))
    $salt = [Convert]::FromBase64String($l[1]); $iv = [Convert]::FromBase64String($l[2])
    $ct = [Convert]::FromBase64String($l[3]); $mac = [Convert]::FromBase64String($l[4])
    $kdf = New-Object Security.Cryptography.Rfc2898DeriveBytes($plain, $salt, 200000)
    $key = $kdf.GetBytes(32)
    $want = (New-Object Security.Cryptography.HMACSHA256(,$kdf.GetBytes(32))).ComputeHash($iv + $ct)
    if ([Convert]::ToBase64String($want) -ne [Convert]::ToBase64String($mac)) { throw 'Wrong password (or the backup file is damaged).' }
    $aes = [Security.Cryptography.Aes]::Create(); $aes.Key = $key; $aes.IV = $iv
    return [Text.Encoding]::UTF8.GetString($aes.CreateDecryptor().TransformFinalBlock($ct, 0, $ct.Length))
}
# The public key the scripts carry. All three scripts that verify releases must hold
# the SAME key: a release signed with a key only one of them knows would update some
# nodes and be refused by others (or by the manual updaters). Throws if any differ.
# The node exe carries it too: src\ScriptSelfUpdate.cpp keeps the maintenance script current.
$KeyScripts = @('setup-digiasset.ps1', 'node\update-binaries.ps1', 'node\update-node.ps1', 'src\ScriptSelfUpdate.cpp')
function Get-ScriptPublicKey {
    $keys = [ordered]@{}
    foreach ($s in $KeyScripts) {
        $raw = Get-Content -Raw (Join-Path $RepoRoot $s)
        $m = if ($s -like '*.cpp') { [regex]::Matches($raw, 'RELEASE_PUBLIC_KEY\s*=\s*"(<RSAKeyValue>.*?</RSAKeyValue>)"') }
             else { [regex]::Matches($raw, "(?m)^\s*\`$ReleasePublicKey\s*=\s*'(<RSAKeyValue>.*?</RSAKeyValue>)'") }
        if ($m.Count -ne 1) { throw "expected exactly one release public key in $s, found $($m.Count)" }
        $keys[$s] = $m[0].Groups[1].Value
    }
    $distinct = @($keys.Values | Select-Object -Unique)
    if ($distinct.Count -ne 1) {
        $first = $keys[$KeyScripts[0]]
        $bad = @($keys.Keys | Where-Object { $keys[$_] -ne $first })
        throw "`$ReleasePublicKey differs between the scripts ($($bad -join ', ') differ from $($KeyScripts[0])) - nodes would disagree about which releases to trust. Make them all identical."
    }
    return $distinct[0]
}

switch ($PSCmdlet.ParameterSetName) {
    'New' {
        if (Test-Path $KeyFile) { throw "A signing key already exists at $KeyFile - refusing to replace it. Nodes trust the existing one." }
        $rsa = New-Object Security.Cryptography.RSACryptoServiceProvider(3072)
        $rsa.PersistKeyInCsp = $false
        Save-PrivateXml $rsa.ToXmlString($true)
        Write-Host "Private key saved (DPAPI, this account only): $KeyFile" -ForegroundColor Green
        Write-Host 'Back it up NOW:  tools\release-key.ps1 -Backup E:\digiasset-release-key.bak' -ForegroundColor Yellow
        Write-Host ''
        Write-Host 'Public key (goes into the scripts as $ReleasePublicKey):' -ForegroundColor Cyan
        Write-Output $rsa.ToXmlString($false)
    }
    'Backup' {
        $pw = Read-Host 'Password for the backup (you will need it to restore)' -AsSecureString
        $pw2 = Read-Host 'Same password again' -AsSecureString
        $a = [Runtime.InteropServices.Marshal]::PtrToStringBSTR([Runtime.InteropServices.Marshal]::SecureStringToBSTR($pw))
        $b = [Runtime.InteropServices.Marshal]::PtrToStringBSTR([Runtime.InteropServices.Marshal]::SecureStringToBSTR($pw2))
        if ($a -ne $b -or $a.Length -lt 12) { throw 'Passwords differ, or shorter than 12 characters.' }
        [IO.File]::WriteAllText($Backup, (Protect-WithPassword (Get-PrivateXml) $pw), (New-Object Text.ASCIIEncoding))
        Write-Host "Backup written: $Backup  (keep it offline; it is useless without the password)" -ForegroundColor Green
    }
    'Restore' {
        if (Test-Path $KeyFile) { throw "A signing key already exists at $KeyFile - delete it first if you really mean to replace it." }
        $pw = Read-Host 'Backup password' -AsSecureString
        $xml = Unprotect-WithPassword ([IO.File]::ReadAllText($Restore)) $pw
        $null = Get-Rsa $xml
        Save-PrivateXml $xml
        Write-Host "Restored to $KeyFile" -ForegroundColor Green
    }
    'Public' { Write-Output (Get-Rsa (Get-PrivateXml)).ToXmlString($false) }
    'Sign' {
        $rsa = Get-Rsa (Get-PrivateXml)
        $sig = $rsa.SignData([IO.File]::ReadAllBytes($Sign), 'SHA256')
        # Self-check against the key the SCRIPTS carry (all three, and they must
        # agree), so a release is never signed with a key the nodes don't know.
        $pub = Get-Rsa (Get-ScriptPublicKey)
        if (-not $pub.VerifyData([IO.File]::ReadAllBytes($Sign), 'SHA256', $sig)) {
            throw "This key does not match `$ReleasePublicKey in $($KeyScripts -join ', ') - nodes would reject the release. Not signed."
        }
        [IO.File]::WriteAllText("$Sign.sig", [Convert]::ToBase64String($sig) + "`n", (New-Object Text.ASCIIEncoding))
        Write-Host "Signed: $Sign.sig" -ForegroundColor Green
    }
    'Verify' {
        $pub = Get-Rsa (Get-ScriptPublicKey)
        $sig = [Convert]::FromBase64String(([IO.File]::ReadAllText("$Verify.sig")).Trim())
        if ($pub.VerifyData([IO.File]::ReadAllBytes($Verify), 'SHA256', $sig)) { Write-Host 'Signature OK' -ForegroundColor Green }
        else { Write-Host 'Signature BAD' -ForegroundColor Red; exit 1 }
    }
    'CheckKeys' {
        $null = Get-ScriptPublicKey   # throws if any differ
        Write-Host "Release public key identical in $($KeyScripts -join ', ')" -ForegroundColor Green
    }
}
