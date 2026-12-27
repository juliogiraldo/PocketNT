# Signing in to Edge with a Microsoft account: where it stops

Work on this has stopped. This is what is known, for whoever goes on.

Seen on a Galaxy S26+ (SM-S947B), PocketNT 0.2.1 plus this branch, `x86-prototype`.

## The open problem

Edge opens its sign-in window (WebView2), which shows:

    Something went wrong. [7q6ch]
    Tag: 7q6ch    Code: -2147023584

The code is `0x80070520`, ERROR_NO_SUCH_LOGON_SESSION.

## Reproduce it without Edge

`FindAccountProviderAsync` fails with the same code. It needs no network account and no WebView2.
In PocketNT, as `C:\wam.ps1`:

```powershell
$ErrorActionPreference='Continue'
function Err($e){ while($e){ '{0} 0x{1:X8} {2}' -f $e.GetType().Name,$e.HResult,$e.Message; $e=$e.InnerException } }
try {
 Add-Type -AssemblyName System.Runtime.WindowsRuntime
 $t=[Windows.Security.Authentication.Web.Core.WebAuthenticationCoreManager,Windows.Security.Authentication.Web.Core,ContentType=WindowsRuntime]
 "type $t"
 $op=[Windows.Security.Authentication.Web.Core.WebAuthenticationCoreManager]::FindAccountProviderAsync('https://login.microsoft.com')
 $as=[System.WindowsRuntimeSystemExtensions].GetMethods()|?{$_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1'}|select -First 1
 $task=$as.MakeGenericMethod([Windows.Security.Credentials.WebAccountProvider,Windows.Security.Credentials,ContentType=WindowsRuntime]).Invoke($null,@($op))
 if($task.Wait(60000)){ "provider: [$($task.Result.Id)] $($task.Result.DisplayName)" } else { 'no answer in 60 s' }
} catch { Err $_.Exception }
```

    powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\wam.ps1

Results in an ARM64 virtual machine:

| Kernel | Result |
| --- | --- |
| before `45a0684` | `0x8007042C`, TokenBroker does not start (1068) |
| with `45a0684` | `0x80070520`, TokenBroker runs |

Both codes are the ones that Edge showed on the phone, before and after that commit.

## What was solved on the way

| Symptom | Cause | Where |
| --- | --- | --- |
| Error 15, 81, 1001; WebView2 ends after 0.7 s | `FSCTL_PIPE_GET_PIPE_ATTRIBUTE` (0x110028), "ServerProcessId", had no answer | `0c90d4a` |
| No typing in the WebView2 page | keys went to the top window's thread, not to the child window of another one | `2143a69` |
| Text stays at the top left of the screen | the app keeps what the keyboard composes until it is done, and no caret was found | `65b1369`, `PanelView.java` |
| `[7q6ca]`, code -2147023828 (`0x8007042C`) | TokenBroker depends on BrokerInfrastructure, which does not start | `45a0684`, `registry.cpp` |

The `PanelView.java` change is tested as logic only. Nobody has confirmed it on a phone yet.

## What is known about 0x80070520

Verified:

- TokenBroker and UserManager both run when the call fails.
- UserManager's service thread registers its RPC interfaces, then waits with a time limit for an unnamed event of its own.
  Nothing sets it. After about 300 s the process ends itself with `0xc0000602`.
- That took ProfSvc with it, which shared the process. `45a0684` gives UserManager a process of its own. It still ends; ProfSvc stays.
- BrokerInfrastructure stops with 1066, service code 5. The cause was not found. The original kernel does the same.

Not verified:

- **Main hypothesis:** UserManager is waiting to hear that a user has logged on. On Windows winlogon would tell it;
  PocketNT has no winlogon, so UserManager knows no user and TokenBroker gets "no such logon session".
- **Other candidate:** `kernel/src/nt/token.cpp` answers TokenLinkedToken with STATUS_NO_SUCH_LOGON_SESSION (0xC000005F),
  which becomes the same Win32 error. It may be the source, or have nothing to do with it.
- Whether Edge can finish the sign-in without this. Once the e-mail form did appear a minute after an error.

## Next steps

1. Run the script with `-vv` and the log on a local disk (it is very slow on a shared one). Find the first
   `c000005f` in the svchost with `tokenbroker.dll`, in the one with `usermgr.dll`, and in lsass. That tells the two candidates apart.
2. If it is TokenLinkedToken: see who asks, and with which token.
3. If it is UserManager: `kernel/src/nt/alpc.cpp` already stands in for winlogon towards the local session manager
   (`stand_in_connect`, `Port::Terminal`, `Port::Logon`). UserManager may need the same. Which interface and call
   is not known; it has to come from public documentation or from watching programs, as CONTRIBUTING.md asks.
4. Check that UserManager then lives longer than 300 s, and try Edge again.

## Tests

The guest tests with the kernel of this branch: 35 of 38 pass. `dotnet`, `forms` and `x64` run out of time in the slow virtual
machine, and failed with the original kernel too. Not run: `gpu`, `graphics`, `direct3d`, `video`, `sound`, `network`.
