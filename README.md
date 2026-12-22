# Control Node

App para Windows compatible con reproductores BluOS (Bluesound, NAD): música, fuentes, lista de temas y ajustes de sonido, con cambio rápido de filtros Dirac Live. Escrito en C++ con Win32, GDI+ y WinHTTP; un solo `.exe`, sin instalación.

![Control Node con datos de prueba](captura.png)

## Descargar

[ControlNode.zip](https://github.com/elcharo/ControlNode/raw/main/descarga/ControlNode.zip) (Windows 10 u 11 de 64 bits). Extraelo y abrí `ControlNode.exe`. No está firmado, así que Windows puede mostrar un aviso.

SHA-256 de `ControlNode.exe`: `e483388c0d6e77b0c02e9f27bbc5a3ac18c7a37bceb264153d54e44bf34e7ca4`

## Uso

Al abrirse busca equipos BluOS en la red local. Si no encuentra ninguno, tocá el nombre de arriba y escribí la dirección IP.

- **Reproduciendo:** tema actual y lista. Un clic en un tema lo reproduce; la cruz lo quita. Aleatorio, repetir y apagado automático.
- **Avance:** tocá o arrastrá la barra para ir a cualquier punto del tema, si la fuente lo permite.
- **Música:** a la izquierda, todas las fuentes del equipo (servicios, presets y entradas). A la derecha, la página de la fuente elegida: recorrer, buscar, reproducir y, con los tres puntos, las opciones que ofrezca el servicio. Recuerda dónde quedaste en cada fuente.
- **Menú del equipo:** al tocar el nombre de arriba se buscan otros equipos o se escribe una IP. En modo compacto también muestra las entradas y los presets.
- **Sonido:** los ajustes de audio que informa el equipo. Los que no se pueden usar indican qué otro ajuste los bloquea.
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
| Ctrl+F | Buscar, en Música |
| Retroceso | Volver, en Música |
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
