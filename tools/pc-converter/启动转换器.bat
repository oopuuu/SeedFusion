@echo off
setlocal
for %%f in ("%~dp0*.pyw") do start "" "python\pythonw.exe" "%%f" %*
