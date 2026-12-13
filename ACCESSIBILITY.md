# Accessibility in ESPHome WPF 7 and Wilo

The goal is to make heating and circulation readings understandable in
Home Assistant on desktop and mobile, including at high zoom and with a
screen reader. The project also includes text-based configuration files.

## Current limitations and alternatives

Dense dashboards and plotted trends can be hard to follow at high zoom.
For a simpler view, use a standard Home Assistant Entities card with the
flow, supply temperature and return temperature sensors. A single reading
does not describe a trend. Browser, theme and card combinations vary.

## Report a barrier

[Open an issue](https://github.com/ressl/esphome-wpf7-wilo-bt/issues/new?template=accessibility.yml)
or email [Robert Ressl](mailto:rr@ressl.ch) with the subject
`ESPHome WPF 7 and Wilo accessibility`. English and German are welcome.
Describe which task was difficult, where you got stuck and what would help.
Details about your environment or assistive technology are optional.
Please omit personal data and private material. No diagnosis or screenshot
is needed.

## Reviewing a change

Give measurements descriptive names and units. Pair colour indicators
with a text label, check the tab order and verify the narrow-screen
layout with sample data.
This guidance is not a claim of formal accessibility conformance.
