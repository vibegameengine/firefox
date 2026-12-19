param(
  [string]$NrRoot = $(if ($env:MAGMA_NR_SRC_ROOT) { $env:MAGMA_NR_SRC_ROOT } else { Join-Path (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $PSScriptRoot))))) "magma-nr-backend" }),
  [string]$GeckoObjDir = $(if ($env:GECKO_OBJ_DIR) { $env:GECKO_OBJ_DIR } else { Join-Path (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $PSScriptRoot))))) "gecko-obj-bedrock-dev" })
)
$ErrorActionPreference = "Stop"
if (-not (Test-Path $NrRoot)) {
  throw "Neural rendering backend source not found at '$NrRoot' (pass -NrRoot or set MAGMA_NR_SRC_ROOT)"
}
$modDir = $PSScriptRoot
$webgpuDir = Split-Path -Parent $modDir
$outDir = Join-Path $GeckoObjDir "dist\bin"
$objDir = Join-Path $GeckoObjDir "vge\bedrock\webgpu\nr"
New-Item -ItemType Directory -Force $objDir | Out-Null

$vcvars = & (Join-Path $NrRoot "scripts\find_vcvars.ps1")
$sources = @(
  (Join-Path $modDir "MagmaNRModule.cpp"),
  (Join-Path $NrRoot "src\kernels.cpp"),
  (Join-Path $NrRoot "src\nr_graph.cpp"),
  (Join-Path $NrRoot "src\nr_model.cpp"),
  (Join-Path $NrRoot "src\reference.cpp"),
  (Join-Path $NrRoot "src\vk_context.cpp"),
  (Join-Path $NrRoot "tools\volk\volk.c")
) | ForEach-Object { '"' + $_ + '"' }
$srcStr = $sources -join " "
$inc = "/I`"$webgpuDir`" /I`"$NrRoot\src`" /I`"$NrRoot\tools\Vulkan-Headers\include`" /I`"$NrRoot\tools\volk`""
$dllOut = Join-Path $outDir "magma_nr.dll"

$cmd = "`"$vcvars`" >nul && cl /nologo /LD /std:c++20 /EHsc /O2 /W3 /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS /DVK_USE_PLATFORM_WIN32_KHR /DVK_ENABLE_BETA_EXTENSIONS $inc /Fo`"$objDir\\`" $srcStr /Fe:`"$dllOut`" /link d3d11.lib d3d12.lib dxgi.lib"
cmd /c $cmd
if ($LASTEXITCODE -ne 0) { throw "magma_nr.dll build failed" }
Get-Item $dllOut | Select-Object FullName, Length, LastWriteTime
