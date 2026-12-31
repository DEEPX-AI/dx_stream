<!-- SPDX-License-Identifier: MIT -->
# Provenance

All code in this repository was written by DEEPX and is MIT (`LICENSE`). The libraries
implement published methods. No code was copied from DEEPX dx_app, Ultralytics or any
GPL/AGPL project.

| Library | Method | Sources used (license) |
|---|---|---|
| `cls_topk` | softmax and top-k | none (textbook) |
| `depth_map` | copy of the model's depth output | none |
| `seg_map` | copy of the model's class map | none |
| `det_rows` | per-class score threshold and NMS on decoded boxes | SSD, Liu et al., ECCV 2016, arXiv:1512.02325; output layout of qfgaohao/pytorch-ssd (MIT) and Linzaer/Ultra-Light-Fast-Generic-Face-Detector-1MB (MIT) |
| `pose_center` | 3x3 peak search, center + size + keypoint offsets, snapping to the nearest keypoint heatmap peak (`multi_pose_decode`) | "Objects as Points", Zhou et al., 2019, arXiv:1904.07850; xingyizhou/CenterNet (MIT) |
| `inst_proto` | prior boxes, box decoding (variances 0.1/0.2), per-class NMS, prototype x coefficient masks | YOLACT, Bolya et al., ICCV 2019, arXiv:1904.02689, and YOLACT++, arXiv:1912.06218; dbolya/yolact (MIT) |

Shared code in `src/core` (tensor access, NMS, label tables, result building) is generic.
The COCO and VOC class names are public dataset labels.

The ImageNet-1k class names (`src/core/imagenet.cpp`, `labels=imagenet`) are the first
lemma of each class's WordNet 3.0 synset, underscores replaced by spaces. Index order is
the standard sorted WordNet ID order (n01440764 = 0 `tench` ... n15075141 = 999
`toilet tissue`). The ID list came from Keras `imagenet_class_index.json`
(https://storage.googleapis.com/download.tensorflow.org/data/imagenet_class_index.json);
each lemma was looked up in WordNet 3.0 through NLTK (`wordnet` corpus) and matches the
Keras names for all 1000 classes. Two names repeat as in WordNet: `crane` (134 bird, 517
machine) and `maillot` (638, 639). The names are WordNet data under this license:

```
WordNet Release 3.0

This software and database is being provided to you, the LICENSEE, by
Princeton University under the following license.  By obtaining, using
and/or copying this software and database, you agree that you have
read, understood, and will comply with these terms and conditions.:

Permission to use, copy, modify and distribute this software and
database and its documentation for any purpose and without fee or
royalty is hereby granted, provided that you agree to comply with
the following copyright notice and statements, including the disclaimer,
and that the same appear on ALL copies of the software, database and
documentation, including modifications that you make for internal
use or for distribution.

WordNet 3.0 Copyright 2006 by Princeton University.  All rights reserved.

THIS SOFTWARE AND DATABASE IS PROVIDED "AS IS" AND PRINCETON
UNIVERSITY MAKES NO REPRESENTATIONS OR WARRANTIES, EXPRESS OR
IMPLIED.  BY WAY OF EXAMPLE, BUT NOT LIMITATION, PRINCETON
UNIVERSITY MAKES NO REPRESENTATIONS OR WARRANTIES OF MERCHANT-
ABILITY OR FITNESS FOR ANY PARTICULAR PURPOSE OR THAT THE USE
OF THE LICENSED SOFTWARE, DATABASE OR DOCUMENTATION WILL NOT
INFRINGE ANY THIRD PARTY PATENTS, COPYRIGHTS, TRADEMARKS OR
OTHER RIGHTS.

The name of Princeton University or Princeton may not be used in
advertising or publicity pertaining to distribution of the software
and/or database.  Title to copyright in this software, database and
any associated documentation shall at all times remain with
Princeton University and LICENSEE agrees to preserve same.
```

Library names describe the output form, not a model. The model to library mapping lives
only in documentation and examples.
