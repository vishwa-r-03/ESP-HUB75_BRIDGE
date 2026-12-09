# LED Signage Cloud Bridge

A platform for remotely managing and scheduling content on Huidu LED screens from a custom web dashboard.

## What is this?

Huidu LED controllers (such as the HD-C16L and HD-D16) play content reliably, but their built-in cloud service has limited storage and no open API for building your own scheduling or advertising platform.

This project connects your own cloud platform to Huidu controllers using Huidu's official Device HTTP SDK, so you can manage screens and content on your own terms.

## Why?

- **Custom scheduling:** book and schedule ads or media on any screen from your own web dashboard.
- **No storage cap:** host media on your own storage instead of Huidu's 2 GB cloud limit.
- **Remote management:** update content, adjust brightness, turn screens on or off, and monitor device health without visiting the site.
- **Reliable playback:** screens keep playing their schedule even if the network goes down.


## Project Structure

```
|- docs/                // Conatins architecture explanation, diagrams and other related documentations. 
|- src/                 // contains all the project files separated into folders which includes header and
|                          implementation for easy debugging and modularity.
|- platformio.ini       // Platform io configuration file
|- README.md            // Project documentation

```

## What's in the project?

- A cloud platform for uploading media, scheduling, and managing screens. The platform build will be a separate repo. Link to it will be added here later.
- A media pipeline that prepares uploaded videos and images for the LED wall.
- A lightweight on-site agent that relays instructions from the cloud to the Huidu controller.

## Status

Early planning and prototyping. Nothing is production-ready yet.

## Who is it for?

Anyone running Huidu-powered LED displays, such as outdoor advertising, retail, or signage networks, who wants full control over their content and scheduling.

## Requirements

- Huidu controllers that support the HTTP SDK (engineering-version cards)
- SDK credentials (`sdkKey` and `sdkSecret`) from Huidu

## Acknowledgements

Built on Huidu's [Device SDK](https://gitee.com/szhuidu/cn.huidu.device.sdk).