# Control Node

Control remoto mínimo para reproductores BluOS (Bluesound, NAD) en Windows, con botones para cambiar rápido de filtro Dirac Live. Escrito en C++ con Win32, GDI+ y WinHTTP; un solo `.exe`, sin instalación.

![Control Node con datos de prueba](captura.png)

## Descargar

[ControlNode.zip](https://github.com/elcharo/ControlNode/raw/main/descarga/ControlNode.zip) (Windows 10 u 11 de 64 bits). Extraelo y abrí `ControlNode.exe`. No está firmado, así que Windows puede mostrar un aviso.

SHA-256 de `ControlNode.exe`: `a10f94ba3cc0d676be4c5f308b8d67584b82c102ec108d64d3cf52738a4534b4`

## Uso

Al abrirse busca equipos BluOS en la red local. Si no encuentra ninguno, tocá el nombre de arriba y escribí la dirección IP.

| Tecla | Acción |
|---|---|
| Espacio | Reproducir o pausar |
| Izquierda / Derecha | Anterior / siguiente |
| Arriba / Abajo, rueda | Volumen |
| M | Silenciar |
| 0 a 9 | Filtro Dirac (0 = sin Dirac) |

La configuración se guarda en `%APPDATA%\ControlNode\config.ini`.

## Compilar

Con Visual Studio, en "x64 Native Tools Command Prompt" (sin probar todavía):

    rc app.rc
    cl /std:c++17 /O2 /EHsc /utf-8 /DUNICODE /D_UNICODE main.cpp app.res /Fe:ControlNode.exe

Con Zig (`pip install ziglang`), que es como se generó el ejecutable: `bash build.sh`

## Estado

Probado en Wine contra un reproductor simulado. Falta probarlo con un equipo real.

El cambio de filtro usa el ajuste `eq-dirac`, que no figura en la [API pública de BluOS](https://bluos.io/wp-content/uploads/2025/06/BluOS-Custom-Integration-API_v1.7.pdf) y puede cambiar con una actualización. Lo documentaron los proyectos [bluesound_alt](https://github.com/aunefyren/bluesound_alt/issues/24) y [Azzurro](https://github.com/jzbz/azzurro).

Proyecto independiente, sin relación con Lenbrook, Bluesound, NAD ni Dirac. BluOS y Dirac Live son marcas de sus dueños.
