# Long-Distance Lamps

Two WiZ lamps let you send a light signal to someone in another room or another city. Each lamp has an ESP32 controller with three touch sensors and a red status LED.

## Touch controls

| Sensor | Gesture | What it does |
| --- | --- | --- |
| Centre | Tap | Turns your lamp on or off. |
| Centre | Double-tap while your lamp is on | Sends a pulse of light to the other lamp over the internet. |
| Brightness | Hold | Adjusts your lamp’s brightness. |
| Brightness | Double-tap | Toggles Dim-to-Warm mode, which makes the light warmer as you dim it. |
| Colour temperature | Hold | Adjusts how warm or cool the light is when Dim-to-Warm is off. |

The **red LED** lights up when the other lamp is on.

## Demo

[Watch the lamps in action](docs/demo.mp4)

## Architecture

The [main Arduino sketch](Long-Distance-Lamps.ino) ties the modules together. It reads touch events, sends commands to the local bulb, handles messages from the other controller, and updates the status LEDs.

| Module | Responsibility |
| --- | --- |
| [TouchModule](src/TouchModule.cpp) | Turns sensor input into taps, double-taps, and hold events. |
| [WifiModule](src/WifiModule.cpp) | Connects the ESP32 to Wi-Fi and manages reconnection. |
| [MqttModule](src/MqttModule.cpp) | Exchanges light pulse commands and lamp status between controllers over the internet. |
| [LampModule](src/LampModule.cpp) | Manages the local lamp’s state, brightness, colour temperature, and light effects. |
| [WizClient](src/WizClient.cpp) | Discovers WiZ bulbs and exchanges commands and status with them over UDP on the local network. |
