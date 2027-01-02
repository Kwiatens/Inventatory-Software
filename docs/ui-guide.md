# UI guide

How the pages of the desktop app look, read and behave, and which shared pieces draw them. Read it before you
change anything on the screen. The goal is that somebody new finds a part, takes 5 and undoes it within five minutes,
without help.

## A page answers one question

| Page | Question |
|---|---|
| Parts | Do I have it, and where is it? |
| Racks | What is in this rack? |
| Projects | Can I build this board, and what is next? |
| History | What happened, and how do I undo it? |

Settings is the fifth name in the top bar. Everything else is a job inside one of these pages: adding parts, counting,
moving, ordering, collecting. If you can't write down the question a new page answers, it isn't a page.

- **Show what helps to answer it.** A part in a list has a value, type, package, rating, place and count. The rest is in
  the opened part. For everything you add, ask who looks at it and when.
- **Draw the real thing.** A rack is drawn as a rack and a label as the paper label. A bar has true proportions. Nothing
  is drawn as decoration.
- **Things open in place.** There are no popups, side panels, dashboards or statistics.
- **What needs a decision comes first.** What is done shrinks to one line.

## The frame

`look::PageCanvas::frame()` starts every page. It draws the page names, the line on top and the keys, and it gives you
the columns: `left`, `text` where text starts, `right` where numbers end, and `top` to `bottom` for the content.

- The page is one column of 92 characters in the centre, also in a wide window.
- The line on top either searches or names the job you are in ("Counting Rack 1"). Its right end says how many or how far.
- The last row has the four to six keys that work right now.
- The last result is at the top right with `u undo` beside it. A problem is one line above the keys.
- Groups are separated by an empty row. There are no borders, boxes or dividing lines.
- At 100x30 the line on top is one row and the small rack pictures become names. Empty rows go first, functions never do.

## The pieces

Pages are drawn on `look::Canvas`, a grid of characters. Use the pieces in `src/ui/look/Pieces.h` before you draw
something by hand.

| Piece | Function | Rule |
|---|---|---|
| The thing the keys work on | `opened()` | A lighter block with an accent edge, one per page |
| A part in a list | `partRow()` | Same columns on every page. A value that repeats is quiet |
| Buttons | `buttons()`, `buttonsRight()` | One main button per block, with its key in it |
| Text field | `field()`, `editField()` | Label at the left, a short hint at the right |
| Rack or organizer | `slotGrid()` | Up to 10 by 10, never scrolls |
| All storage in one line | `storeLine()` | One point per slot |
| Where a part is | `placePicture()` | Name and slot above the storage |
| Project bar | `projectBar()` | The numbers are below it |
| A list that scrolls | `Flow` | Keeps the row with the cursor in view |

`partFacts()` turns a part into the words of its row, like "0.1 µF, Ceramic, 0603, 16 V X7R". Never show the raw
name from a store where these fit.

## Keys

A letter means the same on every page.

| Key | Does | Key | Does |
|---|---|---|---|
| `1` to `5`, `,` | open a page, settings | `c` | collect the parts of a project |
| `/` | search | `o`, `r` | order, receive |
| `Enter` | the main thing | `f` | finish, or all of them |
| `Esc` | back, one step | `s` | later |
| `Space`, `?` | all actions | `i` | I have this one |
| `n` | add | `l`, `v` | open in the store, other store |
| `t`, `a` | take, set count | `b` | go back to here |
| `m`, `p`, `e` | move, print, edit | `+`, `-` | more or fewer |
| `u` | undo | `[`, `]` | other rack |
| `y`, `x` | yes, no | `R` | try to save again |
| `Del` | delete, leave out | `g` | put together, keep apart |

- While the cursor is in a text field, letters and digits are text.
- The count box behind `a` takes `37` to set the count, `+20` to add and `-10` to take.
- Backordered pieces are "on the way" and not in stock. In an order review `+` counts them in and `-` leaves them. On
  the part, `r` asks whether they arrived.
- A part with more pieces than one tube holds has one count and several slots. Pieces are taken from the last one. The
  estimate of what fits only ever gives a note and never refuses anything.
- `/` selects the old search, so the first letter starts a new one and `Right` goes on with the old one.
- Every key is visible on a button, in the last row or in the list behind Space (`App::pageActions()`), and everything
  you can click has a key. `PageCanvas::press()` makes a button do what its key does, so the two can't drift apart.
- A question that changes the stock or an order takes `y` or `x`, because Enter is easy to press twice. Deleting a part
  or a rack is Enter, because `u` brings it back. Nothing brings a project back, so that is `y`.
- If one key changes many parts, show first what will change, like `App::askTakeBack()` does before a whole order or
  everything since a checkpoint goes back.
- A question or a typed number belongs to one thing. If the cursor can land on something else, by a click or a scan,
  end the question or check the id before you save.

## Forms and setups

- One field every second row. `Tab` goes on, `Enter` saves, `Esc` cancels and asks once if something was typed.
- Show what the app understood while the person types: "330 nF" beside `330n`.
- A changed field says what it was. A wrong one gets a yellow hint in its place, and the form doesn't move.
- Settings save every change at once.
- A setup asks one question at a time and shows "2 of 4". Fill in a `Guide` (`GuidePage.cpp`) instead of drawing a page.

## Colours

Colours are roles from `look::Ink`, with the values for both themes in `Canvas.cpp`. Pages never use a colour value.

- The accent is for where you are, for keys and for the main button.
- Yellow is low or needs you, green worked or fits, red is zero or lost. Nothing else has a colour.
- Importance is weight and brightness. The value and the count are bold, and labels are quiet.
- `Ink::Dim` is hard to read on purpose. Use it only for what nobody has to read.
- Look at both themes.

## Words

- Everyday words in sentence case: "Take", "Close to it", "Rack 1, E3". No commit, sync, staging or snapshot.
- Say what happened, with numbers: "Took 5 of 0.1 µF, 36 left".
- If something went wrong, say what happened and what to do now. Say it if nothing was changed.
- No dots, arrows, ticks or capitals as decoration. The one sign is `↗`, for a link that opens in the browser.
- A spot in a rack is a "slot". "Location" is the word when it can also be a drawer or a box. Don't call either a "place".
- A slot is always written "Rack 1, E3" (`look::placeText()`), and a value always as `partFacts()` writes it. What the
  app writes can also be typed, so `resolveStorageInput()` understands "Rack 1, E3" and "R1-E3".

## Before you are done

- [ ] The page is right when it is empty, when nothing was found, when something failed and halfway through the job.
- [ ] It works at 100x30, 120x30 and in a wide window, in both themes.
- [ ] It works with the keyboard alone, and with the mouse alone except for typing.
- [ ] Try it with real parts: 48 resistors in a list, a full rack, a part number like `TPS63031DSKR`.
- [ ] A scan that arrives in the middle doesn't move the cursor to another part or drop what was typed.
- [ ] There is a test in `tests/app/` that presses the keys and reads the screen.
