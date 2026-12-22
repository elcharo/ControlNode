# Control Node

Control para reproductores BluOS (Bluesound, NAD) en Windows: lista de temas, fuentes y ajustes de sonido, con cambio rápido de filtros Dirac Live. Escrito en C++ con Win32, GDI+ y WinHTTP; un solo `.exe`, sin instalación.

![Control Node con datos de prueba](captura.png)

## Descargar

[ControlNode.zip](https://github.com/elcharo/ControlNode/raw/main/descarga/ControlNode.zip) (Windows 10 u 11 de 64 bits). Extraelo y abrí `ControlNode.exe`. No está firmado, así que Windows puede mostrar un aviso.

SHA-256 de `ControlNode.exe`: `15f90d1f6604900031c75f20948ad9a023fc6ee7045338632bd1409e45b75b3c`

## Uso

Al abrirse busca equipos BluOS en la red local. Si no encuentra ninguno, tocá el nombre de arriba y escribí la dirección IP.

- **Reproduciendo:** tema actual y lista. Un clic en un tema lo reproduce; la cruz lo quita. Aleatorio, repetir y apagado automático.
- **Avance:** tocá o arrastrá la barra para ir a cualquier punto del tema, si la fuente lo permite.
- **Menú del equipo:** al tocar el nombre de arriba se ve el equipo con su IP y, debajo, sus entradas y presets. Desde ahí también se buscan otros equipos o se escribe una IP.
- **Sonido:** los ajustes de audio que informa el equipo. Los que no se pueden usar indican qué otro ajuste los bloquea.
- **Compensación de volumen:** cada filtro Dirac puede sumar de 0 a 15 dB para igualarlo con "Sin Dirac". Necesita que el volumen de salida no sea fijo.
- **Momento del ajuste de volumen:** milisegundos entre la orden de cambio y el ajuste, al poner y al sacar un filtro, para que coincida con lo que se escucha.
- **Barra inferior:** reproducción, volumen y filtro Dirac, desde cualquier hoja.
- **Modo compacto:** el ícono junto a la chinche, o la tecla C.

| Tecla | Acción |
|---|---|
| Espacio | Reproducir o pausar |
| Izquierda / Derecha | Anterior / siguiente |
| Mayús + Izquierda / Derecha | Retroceder / adelantar 10 segundos |
| Arriba / Abajo | Volumen (también la rueda sobre la barra) |
| M | Silenciar |
| C | Modo compacto |
| Ctrl+Tab | Cambiar de hoja |
| 0 a 9 | Filtro Dirac (0 = sin Dirac) |

La configuración se guarda en `%APPDATA%\ControlNode\config.ini`.

## Compilar

Con Visual Studio, en "x64 Native Tools Command Prompt" (sin probar todavía):

    rc app.rc
    cl /std:c++17 /O2 /EHsc /utf-8 /DUNICODE /D_UNICODE main.cpp app.res /Fe:ControlNode.exe /link /MANIFEST:NO

Con Zig (`pip install ziglang`), que es como se generó el ejecutable: `bash build.sh`

## Estado

En uso con un Bluesound Node Icon. También se prueba en Wine contra un reproductor simulado.

Los ajustes de sonido, como el filtro Dirac (`eq-dirac`), no figuran en la [API pública de BluOS](https://bluos.io/wp-content/uploads/2025/06/BluOS-Custom-Integration-API_v1.7.pdf) y pueden cambiar con una actualización. Los documentaron los proyectos [bluesound_alt](https://github.com/aunefyren/bluesound_alt/issues/24) y [Azzurro](https://github.com/jzbz/azzurro).

Proyecto independiente, sin relación con Lenbrook, Bluesound, NAD ni Dirac. BluOS y Dirac Live son marcas de sus dueños.
