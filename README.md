Hello!

This is my first GitHub Project; Tetris on an LED Matrix!
This project was inspired by Mixikid on Instagram, so thank you Mixikid.

HOW IT WORKS:
The idea here was to make Tetris, a super simple game, over the top. 
The project features an ESP32-S3 microcontroller, but honestly most old microcontrollers without bt/wifi would work aswell. 
There is a 128X64 OLED display used for the mode selection MENU and displaying the current battery.
For navigation and controls, I used a simple push button and an 10k POT.
For charging the battery I used a BMS Chip, a boost module, a battery cell, a 3.7V 18650 battery, and a switch to divert power to the board.
- In order to read the current battery charge, I had to implement a Wheatstone bridge.


Every behavior was coded in C++.

DEMO VIDEO/IMAGE:


<img width="533" height="715" alt="image" src="https://github.com/user-attachments/assets/dac880e7-e59e-4a79-bc5e-65986466e907" />


https://github.com/user-attachments/assets/4fa29342-ac7d-49ed-8368-6320e7b5804f

