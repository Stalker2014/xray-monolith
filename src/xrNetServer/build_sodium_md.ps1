$ms="C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\MSBuild\Current\Bin\MSBuild.exe"
$env:_CL_="/MD"
& $ms G:\Anomaly\Server\net\third_party\libsodium\builds\msvc\vs2026\libsodium\libsodium.vcxproj /p:Configuration=ReleaseLIB /p:Platform=x64 "/p:OutDir=G:\Anomaly\Server\_build\sodium-md\Release\" "/p:IntDir=G:\Anomaly\Server\_build\sodium-md\objRelease\" /m /v:m /nologo
"EXIT $LASTEXITCODE"
