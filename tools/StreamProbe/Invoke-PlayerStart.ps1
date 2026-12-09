[CmdletBinding()]
param(
    [Parameter(Mandatory)][int]$PlayerProcess,
    [Parameter(Mandatory)][long]$HomeWindow,
    [ValidateSet('start', 'cancel', 'point')][string]$Action = 'start'
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
$install = (Get-AppxPackage -Name VNUpscaler.Player).InstallLocation
$expected = Join-Path $install 'ui\VnUpscaler.WinUI.exe'
$player = Get-Process -Id $PlayerProcess
if ($player.Path -ine $expected) { throw 'The test requires the registered VN Upscaler UI.' }
$playerWindow = [Windows.Automation.AutomationElement]::FromHandle([intptr]$HomeWindow)
if ($playerWindow.Current.ProcessId -ne $PlayerProcess -or $playerWindow.Current.ClassName -ne 'WinUIDesktopWin32WindowClass') {
    throw 'The test requires the exact player home window.'
}
$match = [Windows.Automation.PropertyCondition]::new(
    [Windows.Automation.AutomationElement]::AutomationIdProperty, 'scale.toggle')
$button = $playerWindow.FindFirst([Windows.Automation.TreeScope]::Descendants, $match)
$labels = if ($Action -eq 'cancel') { @('取消倒计时', 'Cancel countdown') } else { @('开始放大', 'Start upscaling') }
if (!$button -or !$button.Current.IsEnabled -or $button.Current.Name -notin $labels) {
    throw "The expected $Action button is unavailable."
}
if ($Action -eq 'point') {
    $rect = $button.Current.BoundingRectangle
    if ($button.Current.IsOffscreen -or $rect.IsEmpty) { throw 'The Start button is not on screen.' }
    [pscustomobject]@{ x = [int]($rect.X + $rect.Width / 2); y = [int]($rect.Y + $rect.Height / 2) } | ConvertTo-Json -Compress
    return
}
$invoke = $button.GetCurrentPattern([Windows.Automation.InvokePattern]::Pattern)
$invoke.Invoke()
