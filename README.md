# Human Calc

Human Calc is a calculator for free-form input: type a formula the way you'd
write it on paper and it gives back a useful result. It understands plain
math, number words, units and currencies, dates and times, and variables that
carry over from one line to the next.

It comes in three forms:

- A command line app, `human_calc.py`, written in Python 3 with no
  third-party packages.
- A web page, `lambda_function.py`, built to run on AWS Lambda
- A C11 port of the engine for native apps, in [`c/`](c/README.md)

## Running it

To run it in its most basic form, just run the main script:

<pre>
$ ./human_calc.py
</pre>

It then reads one line at a time and prints the result of each line. An empty
line, `exit`, or Ctrl-D ends the session.:

## Examples

Here are some examples of what you can do:

<pre>
# Basic math support, including order of operations and parenthesis
42 + 8
= 50
100 + 10 * 5
= 150
(100 + 10) * 5
= 550
5 thousand - 1
= 4,999
three hundred * twenty
= 6,000
8 / 4 (2 + 1)
= 6

# Functions (trig functions use degrees), constants and factorials
sqrt(144)
= 12
sin(30)
= 0.5
pi * 2^2
= 12.56637
5!
= 120

# Hex and binary
0xff + 1
= 0x100
255 in binary
= 0b11111111

# Manual and automatic conversions from similar types
1km + 2500m
= 3.5km
212f in c
= 100°C
5 miles in km
= 8.04672km
1 cup in tbsp
= 16 tablespoons
$100 in EUR
= &#8364;86.18

# Conversions from compound types
53 gb in 1.5 hours as mb/s
= 10.05037mb/s

# Operations on the previous result
1 + 20
= 21
+ 300
= 321
last in English
= Three hundred twenty-one

# Variable declaration and usage
lunch: $25 + $30
= $55.00
tip = 20%
= 0.2
lunch * tip
= $11.00
+ lunch
= $66.00

# A running total of every result since the last reset
reset
= State reset
$12.50
= $12.50
$8.25
= $8.25
$30
= $30.00
sum
= $50.75
average
= $16.92

# Date and time calculations
2021-01-01 + 7 days
= 2021-01-08
2021-06-01 - 2021-01-01
= 5 months
9:00 + 8.5 hours
= 17:30:00
</pre>

## Commands

A few words have special meanings:

| Input | What it does |
|---|---|
| `last` | The previous result (a line that starts with an operator, like `+ 300`, uses it too) |
| `sum`, `average` (or `avg`) | The total or average of the results since the last `reset` |
| `show` | Lists the variables |
| `reset` | Clears the variables, `last` and the running total |
| `now`, `today` | The current date and time, or date |

The command line app also has `.help`, `.debug` (shows how the engine worked
out each line), and ignores lines that start with `#`.

## Currency rates

Currency conversions use exchange rates that are downloaded the first time
they're needed and cached for 72 hours.

## The web version

`lambda_function.py` serves `template_main.html` and answers each calculation
with the result and the engine's saved state, which the page sends back with
the next line. It's built for AWS Lambda; to try it locally, install Flask and
run it from this folder, then open http://127.0.0.1:5000/:

<pre>
$ pip install flask
$ python3 lambda_function.py
</pre>

## License

MIT, see [LICENSE](LICENSE).
