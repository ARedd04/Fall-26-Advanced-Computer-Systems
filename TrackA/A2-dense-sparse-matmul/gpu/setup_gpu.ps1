# setup_gpu.ps1 - one-time setup for the optional GPU (CUDA) part of A2.
# Creates a project-local Python venv (.venv-gpu) with CuPy + the CUDA 13 runtime libraries as pip
# wheels (NVRTC, cuBLAS, cuSPARSE). No CUDA Toolkit install, no nvcc, no Visual Studio needed:
# our kernels (gpu\kernels.cu) are compiled at run time by NVRTC. Needs an NVIDIA driver with
# CUDA 13 support (R580+) and Python 3.12 (py launcher). ~1.5 GB download.
#
#   powershell -ExecutionPolicy Bypass -File .\gpu\setup_gpu.ps1
$ErrorActionPreference = "Stop"
Set-Location (Split-Path $PSScriptRoot)
if (-not (Test-Path ".venv-gpu\Scripts\python.exe")) { py -3.12 -m venv .venv-gpu }
& .venv-gpu\Scripts\python.exe -m pip install --upgrade pip
& .venv-gpu\Scripts\python.exe -m pip install "cupy-cuda13x[ctk]" numpy scipy
& .venv-gpu\Scripts\python.exe gpu\gpu_bench.py --env
